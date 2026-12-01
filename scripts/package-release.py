import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from zipfile import ZIP_DEFLATED, ZipFile


PROJECT = Path(__file__).resolve().parents[1]
BUILD = PROJECT / "build-release"
BOARD = "ESP32-2432S028R"
FLASH_LAYOUT = {
    "bootloader": (0x1000, 0x7000),
    "partition-table": (0x8000, 0x1000),
    "app": (0x10000, 0x180000),
    "otadata": (0x330000, 0x2000),
}


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def build_release(idf):
    version = subprocess.check_output(idf + ["--version"], cwd=PROJECT, encoding="utf-8").strip()
    if version != "ESP-IDF v5.4.4":
        raise ValueError(f"Use o ESP-IDF v5.4.4 para esta distribuição. Encontrado: {version}")

    subprocess.run(
        idf + ["-B", str(BUILD), "-D", f"SDKCONFIG={BUILD / 'sdkconfig'}",
               "-D", "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.release.defaults", "build"],
        cwd=PROJECT, check=True,
    )
    config = read_json(BUILD / "config" / "sdkconfig.json")
    if (config["IDF_TARGET"] != "esp32" or config["ESPTOOLPY_FLASHSIZE"] != "4MB" or
            config["PARTITION_TABLE_CUSTOM_FILENAME"] != "partitions.csv" or
            config.get("NEXAPANEL_SETUP_PASSWORD") != "" or
            config.get("NEXAPANEL_ALLOW_INSECURE_DEVELOPMENT")):
        raise ValueError("O build-release precisa usar o perfil de distribuição da CYD.")
    return version


def flash_images():
    flasher = read_json(BUILD / "flasher_args.json")
    if flasher["extra_esptool_args"]["chip"] != "esp32":
        raise ValueError("O alvo do binário precisa ser esp32.")
    flags = flasher["write_flash_args"]
    if flags != ["--flash_mode", "dio", "--flash_size", "4MB", "--flash_freq", "40m"]:
        raise ValueError("Parâmetros de flash incompatíveis com o perfil da CYD.")

    images = {}
    for kind, (offset, capacity) in FLASH_LAYOUT.items():
        settings = flasher[kind]
        if (int(settings["offset"], 0) != offset or settings["encrypted"] != "false" or
                flasher["flash_files"].get(hex(offset)) != settings["file"]):
            raise ValueError(f"Entrada de gravação inesperada para {kind}.")
        path = (BUILD / settings["file"]).resolve()
        if not path.is_relative_to(BUILD) or path.suffix != ".bin":
            raise ValueError(f"Arquivo de gravação inesperado para {kind}.")
        data = path.read_bytes()
        if not 0 < len(data) <= capacity:
            raise ValueError(f"O tamanho do binário excede a área de {kind}.")
        images[kind] = (hex(offset), path.name, data)
    return flags, images


def package(output, version, sdk):
    description = read_json(BUILD / "project_description.json")
    if description["project_version"] != version:
        raise ValueError("A versão do build diverge de version.txt.")

    flags, images = flash_images()
    hashes = {name: hashlib.sha256(data).hexdigest() for _, name, data in images.values()}
    contract = read_json(PROJECT / "contracts" / "v1" / "manifest.json")
    manifest = {
        "name": "nexapanel-firmware",
        "version": version,
        "board": BOARD,
        "chip": "esp32",
        "display": "ILI9341",
        "touch": "XPT2046",
        "flashBytes": 4 * 1024 * 1024,
        "sdk": sdk,
        "contractVersion": contract["contractVersion"],
        "images": [
            {"kind": kind, "offset": offset, "file": name, "bytes": len(data), "sha256": hashes[name]}
            for kind, (offset, name, data) in images.items()
        ],
    }
    install = [*flags, *(f"{offset} {name}" for offset, name, _ in images.values())]
    app_offset, app_name, _ = images["app"]
    update = [*flags, f"{app_offset} {app_name}"]

    with TemporaryDirectory(prefix="nexapanel-release-", dir=output.parent) as stage:
        temporary = Path(stage) / "release.zip"
        with ZipFile(temporary, "x", compression=ZIP_DEFLATED) as archive:
            for _, name, data in images.values():
                archive.writestr(name, data)
            archive.writestr("manifest.json", json.dumps(manifest, indent=2) + "\n")
            archive.writestr("SHA256SUMS", "".join(f"{value}  {name}\n" for name, value in hashes.items()))
            archive.writestr("flash-install.args", "\n".join(install) + "\n")
            archive.writestr("flash-app.args", "\n".join(update) + "\n")
        temporary.rename(output)
    print(f"{output}\nSHA-256: {hashlib.sha256(output.read_bytes()).hexdigest()}")


def main():
    parser = argparse.ArgumentParser(description=f"Compila e empacota o firmware para {BOARD}.")
    parser.add_argument("--output", required=True, type=Path, help="Diretório de saída do ZIP")
    args = parser.parse_args()
    if not (idf_path := os.environ.get("IDF_PATH")):
        raise ValueError("Execute no terminal do ESP-IDF v5.4.4.")
    version = (PROJECT / "version.txt").read_text(encoding="utf-8").strip()
    output = args.output.resolve() / f"NexaPanel-Firmware-{version}-{BOARD}.zip"
    if output.exists():
        raise FileExistsError(f"O pacote já existe em {output}.")
    sdk = build_release([sys.executable, str(Path(idf_path) / "tools" / "idf.py")])
    output.parent.mkdir(parents=True, exist_ok=True)
    package(output, version, sdk)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"Pacote do firmware não gerado. {error}") from None
