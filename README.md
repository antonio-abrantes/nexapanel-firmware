# NexaPanel Firmware

Firmware em C para transformar uma placa ESP32 com tela sensível ao toque em um painel configurável. A interface roda em LVGL, e a administração do NexaPanel permite publicar páginas, definir atalhos de automação e vincular um computador ao painel.

## Placa utilizada

<img src="docs/ESP32-2432S028.png" alt="Placa ESP32-2432S028 usada no NexaPanel" width="460">

| Especificação | Valor |
| --- | --- |
| Marca | TENSTAR ROBOT |
| Modelo anunciado | ESP32-2432S028 |
| Variante usada pelo firmware | ESP32-2432S028R clássica (CYD) |
| Microcontrolador da unidade usada | ESP32-D0WD-V3 rev. 3.1 |
| Tela | TFT de 2,8″ com controlador ILI9341 |
| Resolução e orientação do painel | 320 × 240 px em paisagem |
| Toque | Resistivo, controlador XPT2046 |
| Flash da unidade usada | 4 MiB |
| Conectividade usada | Wi-Fi de 2,4 GHz |
| Personalizável (anúncio) | Sim |
| Origem (anúncio) | China (CN) |
| Produto químico de alta preocupação (anúncio) | Nenhum declarado |

## Telas de exemplo

![Computador, Automações, Mídia e Relógio nos temas Nexa Dark e Terminal CRT](docs/telas-nexapanel.png)

As duas versões mostram as quatro telas acessadas pelos atalhos de **Início**. As métricas, o clima, a mídia e as ações exibem dados ilustrativos.

| Tela | O que mostra |
| --- | --- |
| **Computador** | Uso de CPU, GPU e memória, atividade dos processadores lógicos e temperaturas quando disponíveis. |
| **Automações** | Até seis ações habilitadas no servidor para aquele painel, incluindo atalhos de acionamento e de liga/desliga. |
| **Mídia** | Faixa atual, reprodução e volume conforme as permissões do agente e as capacidades do computador. |
| **Relógio** | Hora, data, semana e, com localização configurada no servidor, temperatura, umidade e pôr do sol. |

O tema pode ser alterado no painel em **Conf → Aparência**. A administração também pode definir o tema nos detalhes do painel. Com **Usar escolha do ESP**, a preferência local vale inclusive offline.

## Projetos complementares

| Repositório | Função |
| --- | --- |
| [NexaPanel Server](https://github.com/antonio-abrantes/nexapanel-server) | Servidor central com administração web, pareamento, editor de páginas, ações e distribuição de métricas. |
| [NexaPanel Agent](https://github.com/antonio-abrantes/nexapanel-agent) | Aplicativo Windows opcional que envia métricas e oferece controles autorizados de mídia e volume. |

## Compilar e gravar

Use o **ESP-IDF 5.4.4** com o target **`esp32`**. O gerenciador de componentes resolve o LVGL 9.3.0 e o driver ILI9341 no primeiro build. Abra um terminal ESP-IDF na raiz deste repositório.

```powershell
idf.py --version
idf.py build
```

Conecte a placa por USB com um cabo de dados e identifique a porta serial. Substitua `COM4` pela porta da sua placa. A gravação substitui o firmware instalado.

```powershell
[System.IO.Ports.SerialPort]::GetPortNames()
idf.py -p COM4 -b 115200 flash monitor
```

Use `Ctrl+]` para sair do monitor. Para criar um pacote de distribuição para gravação USB, use o [empacotador](scripts/package-release.py) no mesmo terminal:

```powershell
python .\scripts\package-release.py --output .\dist
```

## Configurar e parear

1. Inicie o [NexaPanel Server](https://github.com/antonio-abrantes/nexapanel-server) em um endereço acessível pelo painel.
2. No painel, abra **Conf → Configurar Wi-Fi**. Conecte o celular ou computador à rede temporária usando a senha exibida e abra `http://192.168.4.1`.
3. No portal, informe a rede Wi-Fi, o nome do painel e a URL do servidor. O perfil de distribuição exige HTTPS com certificado confiável pelo firmware.
4. Aprove o código em **Pareamentos** na administração web. O painel restaura a última configuração válida em cache quando inicia sem conexão. Ações remotas, métricas e mídia dependem de suas respectivas conexões.
5. Para usar **Computador** e **Mídia**, instale e pareie o agente Windows. Na administração, abra os detalhes do painel e selecione o PC em **Computador e Mídia**.

## Pinagem da CYD clássica

| Subsistema | GPIO |
| --- | --- |
| Display ILI9341 | SCLK 14, MOSI 13, MISO 12, CS 15, DC 2, backlight 21 |
| Toque XPT2046 | CLK 25, MOSI 32, MISO 39, CS 33, IRQ 36 |

O display usa o perfil de inicialização ILI9341_2. A calibração de toque usa X de 300 a 3700 e Y de 550 a 3750. Consulte a pinagem, orientação e os limites em [board_config.h](main/board_config.h). Versões da placa com outro controlador de tela ou toque precisam de adaptação.

## Referências

- [Pinout do ESP32-2432S028R](https://github.com/limpens/esp32-2432S028R)
- [Exemplo de relógio com ESP-IDF para a CYD](https://github.com/edemko/esp32-2432s028r-idf-clock)
- [Driver ILI9341 no ESP Component Registry](https://components.espressif.com/components/espressif/esp_lcd_ili9341)
- [LVGL no ESP Component Registry](https://components.espressif.com/components/lvgl/lvgl)
