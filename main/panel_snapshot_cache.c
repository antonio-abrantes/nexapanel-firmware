#include "panel_snapshot_cache.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "mbedtls/sha256.h"

#define CACHE_SLOT_BYTES 0x10000
#define CACHE_SLOT_COUNT 2
#define CACHE_SUBTYPE ((esp_partition_subtype_t)0x40)
#define CACHE_MAGIC UINT32_C(0x4E585331)
#define CACHE_FORMAT 1
#define DIGEST_BYTES 32
#define FLASH_ALIGNMENT 16

typedef struct {
    uint32_t magic, version, generation, size, revision;
    uint8_t owner[PANEL_CACHE_OWNER_BYTES];
    char profile_id[65], hash[65];
    uint8_t reserved[10];
} cache_header_t;

/* Each slot starts with a commit digest, followed by the header and the body. */
#define CACHE_BODY_OFFSET (DIGEST_BYTES + sizeof(cache_header_t))
_Static_assert(sizeof(cache_header_t) == 192, "snapshot cache header layout");
_Static_assert(CACHE_BODY_OFFSET % FLASH_ALIGNMENT == 0, "snapshot cache alignment");
_Static_assert(CACHE_BODY_OFFSET + PANEL_SNAPSHOT_BYTES <= CACHE_SLOT_BYTES, "snapshot cache capacity");

static const char *TAG = "nexapanel-cache";
static const esp_partition_t *cache_partition;
static int active_slot = -1;

static size_t slot_offset(unsigned slot) { return slot * CACHE_SLOT_BYTES; }

esp_err_t panel_snapshot_cache_init(void) {
    active_slot = -1;
    cache_partition = NULL;
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, CACHE_SUBTYPE, "nexa_cache");
    if (!partition) return ESP_ERR_NOT_FOUND;
    uint32_t physical_size;
    esp_err_t err = esp_flash_get_physical_size(partition->flash_chip, &physical_size);
    if (err != ESP_OK) return err;
    if (physical_size < 0x400000 || partition->size != CACHE_SLOT_BYTES * CACHE_SLOT_COUNT ||
        partition->address > physical_size - partition->size || !partition->erase_size ||
        partition->erase_size % FLASH_ALIGNMENT != 0 ||
        CACHE_SLOT_BYTES % partition->erase_size != 0 || partition->address % partition->erase_size != 0)
        return ESP_ERR_INVALID_SIZE;
    cache_partition = partition;
    ESP_LOGI(TAG, "Flash física=%lu bytes; cache em 0x%lx, %lu bytes",
        (unsigned long)physical_size, (unsigned long)partition->address, (unsigned long)partition->size);
    return ESP_OK;
}

bool panel_snapshot_cache_owner(const panel_identity_t *identity, uint8_t owner[PANEL_CACHE_OWNER_BYTES]) {
    if (identity->blocked != PANEL_AUTH_ACTIVE || !identity->server_url[0] || !identity->panel_id[0] ||
        !identity->token[0]) return false;
    const char *fields[] = {identity->server_url, identity->panel_id, identity->token};
    mbedtls_sha256_context context;
    mbedtls_sha256_init(&context);
    int result = mbedtls_sha256_starts(&context, 0);
    for (size_t i = 0; result == 0 && i < sizeof(fields) / sizeof(fields[0]); ++i)
        result = mbedtls_sha256_update(&context, (const uint8_t *)fields[i], strlen(fields[i]) + 1);
    if (result == 0) result = mbedtls_sha256_finish(&context, owner);
    mbedtls_sha256_free(&context);
    return result == 0;
}

static bool header_valid(const cache_header_t *header) {
    return header->magic == CACHE_MAGIC && header->version == CACHE_FORMAT && header->generation &&
        header->size && header->size <= PANEL_SNAPSHOT_BYTES && header->revision && header->revision <= INT32_MAX &&
        header->profile_id[0] && memchr(header->profile_id, '\0', sizeof(header->profile_id)) &&
        header->hash[64] == '\0' && strlen(header->hash) == 64;
}

static esp_err_t read_committed(unsigned slot, cache_header_t *header) {
    const size_t offset = slot_offset(slot);
    esp_err_t err = esp_partition_read(cache_partition, offset + DIGEST_BYTES, header, sizeof(*header));
    if (err != ESP_OK) return err;
    if (!header_valid(header)) return ESP_ERR_NOT_FOUND;
    uint8_t marker[DIGEST_BYTES], digest[DIGEST_BYTES];
    err = esp_partition_read(cache_partition, offset, marker, sizeof(marker));
    if (err != ESP_OK) return err;
    if (mbedtls_sha256((const uint8_t *)header, sizeof(*header), digest, 0) != 0) return ESP_FAIL;
    return memcmp(marker, digest, sizeof(marker)) ? ESP_ERR_NOT_FOUND : ESP_OK;
}

static esp_err_t verify_committed_body(unsigned slot, const cache_header_t *header) {
    mbedtls_sha256_context context;
    mbedtls_sha256_init(&context);
    int result = mbedtls_sha256_starts(&context, 0);
    uint8_t buffer[512], digest[DIGEST_BYTES];
    esp_err_t err = ESP_OK;
    const size_t offset = slot_offset(slot) + CACHE_BODY_OFFSET;
    for (size_t read = 0; result == 0 && read < header->size;) {
        size_t count = header->size - read;
        if (count > sizeof(buffer)) count = sizeof(buffer);
        err = esp_partition_read(cache_partition, offset + read, buffer, count);
        if (err != ESP_OK) break;
        result = mbedtls_sha256_update(&context, buffer, count);
        read += count;
    }
    if (err == ESP_OK && result == 0) result = mbedtls_sha256_finish(&context, digest);
    mbedtls_sha256_free(&context);
    if (err != ESP_OK) return err;
    if (result != 0) return ESP_FAIL;
    return panel_snapshot_digest_matches(digest, header->hash) ? ESP_OK : ESP_ERR_INVALID_CRC;
}

panel_snapshot_t *panel_snapshot_cache_load(const uint8_t owner[PANEL_CACHE_OWNER_BYTES], uint32_t before,
                                            panel_snapshot_slot_t *slot) {
    if (!cache_partition) return NULL;
    cache_header_t headers[CACHE_SLOT_COUNT];
    bool eligible[CACHE_SLOT_COUNT];
    for (unsigned i = 0; i < CACHE_SLOT_COUNT; ++i) {
        const cache_header_t *header = &headers[i];
        eligible[i] = read_committed(i, &headers[i]) == ESP_OK &&
            (!before || header->generation < before) && !memcmp(header->owner, owner, PANEL_CACHE_OWNER_BYTES);
    }
    unsigned first = eligible[1] && (!eligible[0] || headers[1].generation > headers[0].generation) ? 1 : 0;
    for (unsigned attempt = 0; attempt < CACHE_SLOT_COUNT; ++attempt) {
        unsigned index = (first + attempt) % CACHE_SLOT_COUNT;
        if (!eligible[index]) continue;
        const cache_header_t *header = &headers[index];
        char *body = malloc(header->size);
        if (!body) {
            ESP_LOGW(TAG, "Slot %u ignorado: memória insuficiente", index);
            continue;
        }
        panel_snapshot_reference_t reference = {.revision = header->revision};
        memcpy(reference.profile_id, header->profile_id, sizeof(reference.profile_id));
        memcpy(reference.hash, header->hash, sizeof(reference.hash));
        const char *error = "hash_mismatch";
        panel_snapshot_t *snapshot = NULL;
        esp_err_t err = esp_partition_read(cache_partition, slot_offset(index) + CACHE_BODY_OFFSET, body, header->size);
        if (err == ESP_OK && panel_snapshot_verify_hash(body, header->size, header->hash))
            snapshot = panel_snapshot_parse(body, header->size, &reference, &error);
        free(body);
        if (snapshot) {
            *slot = (panel_snapshot_slot_t){.slot = index, .generation = header->generation};
            return snapshot;
        }
        ESP_LOGW(TAG, "Slot %u ignorado: %s", index, err == ESP_OK ? error : esp_err_to_name(err));
    }
    return NULL;
}

void panel_snapshot_cache_select(const panel_snapshot_slot_t *slot) {
    active_slot = slot ? (int)slot->slot : -1;
}

esp_err_t panel_snapshot_cache_stage(const uint8_t owner[PANEL_CACHE_OWNER_BYTES],
                                     const panel_snapshot_reference_t *reference, char *body, size_t size,
                                     panel_snapshot_slot_t *slot) {
    if (!cache_partition) return ESP_ERR_NOT_FOUND;
    if (!size || size > PANEL_SNAPSHOT_BYTES) return ESP_ERR_INVALID_SIZE;
    uint32_t last_generation = 0, protected_generation = 0;
    int protected_slot = active_slot;
    for (unsigned i = 0; i < CACHE_SLOT_COUNT; ++i) {
        cache_header_t header;
        esp_err_t err = read_committed(i, &header);
        if (err == ESP_ERR_NOT_FOUND) continue;
        if (err != ESP_OK) return err;
        if (header.generation > last_generation) last_generation = header.generation;
        if (active_slot < 0 && header.generation > protected_generation &&
            !memcmp(header.owner, owner, PANEL_CACHE_OWNER_BYTES)) {
            err = verify_committed_body(i, &header);
            if (err == ESP_ERR_INVALID_CRC) continue;
            if (err != ESP_OK) return err;
            protected_slot = (int)i;
            protected_generation = header.generation;
        }
    }
    if (last_generation == UINT32_MAX) return ESP_ERR_INVALID_STATE;
    unsigned target = protected_slot == 0 ? 1 : 0;
    cache_header_t header = {
        .magic = CACHE_MAGIC, .version = CACHE_FORMAT, .generation = last_generation + 1,
        .size = size, .revision = reference->revision,
    };
    memcpy(header.owner, owner, sizeof(header.owner));
    memcpy(header.profile_id, reference->profile_id, sizeof(header.profile_id));
    memcpy(header.hash, reference->hash, sizeof(header.hash));
    if (!header_valid(&header)) return ESP_ERR_INVALID_ARG;
    const size_t offset = slot_offset(target);
    const size_t erase_size = cache_partition->erase_size;
    const size_t erase_bytes = ((CACHE_BODY_OFFSET + size + erase_size - 1) / erase_size) * erase_size;
    esp_err_t err = esp_partition_erase_range(cache_partition, offset, erase_bytes);
    if (err != ESP_OK) return err;
    err = esp_partition_write(cache_partition, offset + DIGEST_BYTES, &header, sizeof(header));
    if (err != ESP_OK) return err;
    const size_t aligned = size - size % FLASH_ALIGNMENT;
    if (aligned) {
        err = esp_partition_write(cache_partition, offset + CACHE_BODY_OFFSET, body, aligned);
        if (err != ESP_OK) return err;
    }
    if (size != aligned) {
        uint8_t tail[FLASH_ALIGNMENT];
        memset(tail, 0xFF, sizeof(tail));
        memcpy(tail, body + aligned, size - aligned);
        err = esp_partition_write(cache_partition, offset + CACHE_BODY_OFFSET + aligned, tail, sizeof(tail));
        if (err != ESP_OK) return err;
    }
    cache_header_t verified;
    err = esp_partition_read(cache_partition, offset + DIGEST_BYTES, &verified, sizeof(verified));
    if (err != ESP_OK) return err;
    if (memcmp(&header, &verified, sizeof(header))) return ESP_ERR_INVALID_CRC;
    err = esp_partition_read(cache_partition, offset + CACHE_BODY_OFFSET, body, size);
    if (err != ESP_OK) return err;
    if (!panel_snapshot_verify_hash(body, size, reference->hash)) return ESP_ERR_INVALID_CRC;
    *slot = (panel_snapshot_slot_t){.slot = target, .generation = header.generation};
    if (mbedtls_sha256((const uint8_t *)&verified, sizeof(verified), slot->commit_digest, 0) != 0)
        return ESP_FAIL;
    return ESP_OK;
}

esp_err_t panel_snapshot_cache_commit(const panel_snapshot_slot_t *slot) {
    if (!cache_partition || slot->slot >= CACHE_SLOT_COUNT || (int)slot->slot == active_slot)
        return ESP_ERR_INVALID_STATE;
    const size_t offset = slot_offset(slot->slot);
    cache_header_t header;
    esp_err_t err = esp_partition_read(cache_partition, offset + DIGEST_BYTES, &header, sizeof(header));
    if (err != ESP_OK) return err;
    if (!header_valid(&header) || header.generation != slot->generation) return ESP_ERR_INVALID_STATE;
    uint8_t digest[DIGEST_BYTES], marker[DIGEST_BYTES];
    if (mbedtls_sha256((const uint8_t *)&header, sizeof(header), digest, 0) != 0) return ESP_FAIL;
    if (memcmp(digest, slot->commit_digest, sizeof(digest))) return ESP_ERR_INVALID_CRC;
    err = esp_partition_write(cache_partition, offset, digest, sizeof(digest));
    if (err != ESP_OK) return err;
    err = esp_partition_read(cache_partition, offset, marker, sizeof(marker));
    if (err != ESP_OK) return err;
    if (memcmp(marker, digest, sizeof(marker))) return ESP_ERR_INVALID_CRC;
    panel_snapshot_cache_select(slot);
    ESP_LOGI(TAG, "Commit durável: slot=%u geração=%lu revisão=%lu", slot->slot,
        (unsigned long)slot->generation, (unsigned long)header.revision);
    return ESP_OK;
}
