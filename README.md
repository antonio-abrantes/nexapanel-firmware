# CYD Panel Base — ESP32-2432S028R

**Versão 0.1.0 / base experimental — revisão3 aceita visualmente pelo usuário em17/11/2026.** Firmware independente escrito em C com ESP-IDF5.4.4, LVGL9.3, driver ILI9341 e XPT2046 (touch por SPI em software).

O usuário confirmou resultado visual correto após a revisão3. Preservar o caminho de pixels/DMA, SPI20 MHz e calibração recuperada. O aceite visual não comprova todos os critérios individuais de gestos, NVS ou uso de memória.

**Revisão3:** a inicialização segue **ILI9341_2_DRIVER**, recuperado do teste de18/10, com marcador `DISPLAY REV3 perfil=ILI9341_2`. Essa revisão foi aceita por relato do usuário. Pacotes históricos ficam em `docs/pacotes/` na raiz do workspace.

## Ecossistema NexaPanel — organização planejada

| Repositório independente | Papel |
|---|---|
| `nexapanel-firmware` | Este firmware; caminho atual ainda é `cyd-panel-base` |
| `nexapanel-server` | Servidor Node/TypeScript, API, dados, ações e agentes |
| `nexapanel-web` | Administração React e editor de páginas |
| `nexapanel-agent` | Agente Windows opcional, métricas e controles autorizados |

Todos ficarão em `projects/`, com Git/build/versões próprios e READMEs cruzados. Os demais diretórios ainda não foram criados; owner/URLs GitHub serão preenchidos antes de publicação. Não há monorepo ou imports de código das pastas irmãs.

O [plano completo](../../docs/plans/PLANO-IMPLEMENTACAO-NEXAPANEL.md) e o [checklist das quinze specs](../../docs/specs/checklist.md) definem a implementação. A primeira etapa reorganiza/funda os repositórios preservando esta base funcional; nenhuma nova fase foi implementada nesta rodada de documentação.

Ao iniciar, aparecem **barras vermelha, verde, azul, branca e preta sem LVGL por 5 segundos**, depois **cores, texto e contador LVGL por 5 segundos**; em seguida abre o painel. `NEXAPANEL_DISPLAY_SELF_TEST` fica ligado por padrão. Registrar em qual etapa aparece qualquer corrupção.

## O que já está implementado

- Display em **paisagem, 320 × 240** e backlight.
- Cinco telas demonstrativas: Computador, Player, Automações, Monitoramento e Eventos.
- Setas de navegação e gesto lateral no touch (calibração recuperada da aplicação anterior).
- Alternância automática, iniciada somente depois de 30 segundos sem interação, com troca a cada 10 segundos.
- Botão AUTO ON/OFF e preferência persistida na **NVS** (após reiniciar).
- Informações reais **não estão implementadas**: não simula métricas nem executa comandos reais.

**Atenção:** cache da configuração completa em LittleFS, conectividade com servidor, administração web, OTA, Wi-Fi e agentes de PC pertencem às próximas fases. Este projeto valida inicialmente a interface e o hardware. Não o exponha à internet.

## Placa suportada

ESP32-2432S028R clássica, **ESP32-WROOM-32**, display **ILI9341**, toque resistivo **XPT2046**, flash tipicamente **4 MB**, sem PSRAM.

| Sinal | GPIO |
| --- | ---: |
| ILI9341 SCLK | 14 |
| ILI9341 MOSI | 13 |
| ILI9341 MISO | 12 |
| ILI9341 CS | 15 |
| ILI9341 DC | 2 |
| Backlight (alto = ligado) | 21 |
| XPT2046 CLK | 25 |
| XPT2046 DIN / MOSI | 32 |
| XPT2046 DOUT / MISO | 39 |
| XPT2046 CS | 33 |
| XPT2046 IRQ | 36 |

**Não usar `idf.py set-target esp32s3` nesta placa.** Se seu módulo for S3 ou possuir LCD ST7789, o projeto precisa ser adaptado. A placa com duas entradas USB pode ter outra revisão.

## Preparar o ambiente no Windows (PowerShell)

1. Instale o **ESP-IDF 5.4.4** (igual à versão usada no Juvenal, desde que a instalação inclua o target ESP32). Abra o terminal **ESP-IDF PowerShell** do instalador ou ative o ambiente do ESP-IDF já instalado. Não utilize um PowerShell sem o ambiente ativado.
2. Use a pasta `C:\Projects\NexaPanel\projects\cyd-panel-base`.
3. Execute os comandos a seguir **um por vez**:

```powershell
cd C:\Projects\NexaPanel\projects\cyd-panel-base
idf.py --version
$env:IDF_TARGET = 'esp32'
idf.py build
```

O `idf.py build` pode baixar **LVGL** e o driver **ILI9341** pelo gerenciador oficial de componentes na primeira execução; é necessário acesso à internet.

4. Conecte a placa com **cabo USB que transmita dados** e identifique a porta COM:

```powershell
[System.IO.Ports.SerialPort]::GetPortNames()
```

5. A porta informada pelo usuário é **COM3**:

```powershell
idf.py -p COM3 -b 115200 flash monitor
```

O comando grava e exibe logs. Para sair do monitor: `Ctrl+]`. **A gravação substitui o firmware atualmente instalado na placa.** Não execute `erase-flash` nem apague partições manualmente.

## Teste manual de aceite

Antes da navegação, conferir as cinco cores nas etapas RAW e LVGL, texto legível e contador estável. Não considerar o defeito resolvido apenas porque compila. Roteiro: [verificação do display](../../docs/hardware/esp32-2432s028r-display.md).

1. Display mostra `COMPUTADOR` e texto informativo, sem valores inventados.
2. Toque nos botões `<` e `>` e confirme as cinco telas.
3. Deslize lateralmente; conferir o touch conforme a referência recuperada abaixo.
4. Toque `AUTO OFF` para ativar `AUTO ON`; após 30s sem interação, as páginas passam a trocar a cada 10s.
5. Reinicie a placa: a preferência `AUTO ON/OFF` deve permanecer.
6. Confira no monitor serial o registro `CYD pronto! Heap livre=...` e anote o valor.

## Touch recuperado

Os limites são **X300–3700 e Y550–3750**, centralizados em `main/board_config.h`. Leitura e normalização ficam em `main/board_touch.c`, com saída X0–319/Y0–239. Essa calibração não foi alterada pela correção do display.

Não iniciar nova calibração nem remapear widgets como primeiro procedimento. Usar o [roteiro de cinco alvos](../../docs/hardware/esp32-2432s028r-touch.md) e conferir orientação/comandos apenas se houver erro de correspondência.

## Estrutura

```text
cyd-panel-base/
├── CMakeLists.txt
├── sdkconfig.defaults
├── main/
│   ├── CMakeLists.txt
│   ├── idf_component.yml
│   ├── Kconfig.projbuild
│   ├── board_config.h
│   ├── board_display.c / .h
│   ├── board_touch.c / .h
│   └── main.c
```

## Limitações e diagnóstico

- **Tela branca:** pode ser driver diferente (ST7789, por exemplo), orientação errada ou backlight. Confira o chip/revisão física.
- **Touch não funciona:** preservar os parâmetros recuperados e conferir estado/IRQ/orientação conforme o documento de touch; não alterar fios da placa.
- **Build falha por dependência:** confira internet, ESP-IDF 5.4.x e o ambiente ativado; copie as mensagens de erro completas.
- **Não aparece porta COM:** teste outro cabo USB, driver serial e Gerenciador de Dispositivos.
- **Estado visual:** revisão3 aceita pelo usuário. O erro de DLL observado no compilador do ambiente do agente é histórico e não indica defeito no hardware/ambiente funcional do usuário. Recursos dinâmicos/servidor/agente permanecem planejados.

## Referências

- https://github.com/limpens/esp32-2432S028R
- https://github.com/edemko/esp32-2432s028r-idf-clock
- https://components.espressif.com/components/espressif/esp_lcd_ili9341
- https://components.espressif.com/components/lvgl/lvgl
