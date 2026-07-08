# BLINK Firmware — Aviônica Minerva Rockets

Sistema de aquisição de dados em voo para foguetes, baseado em **ESP32** com **FreeRTOS**.  
Captura dados de múltiplos sensores a **200 Hz** e os grava em cartão SD com rotação automática de arquivos.

---

## Sumário

1. [Hardware](#hardware)
2. [Arquitetura do Firmware](#arquitetura-do-firmware)
3. [Taxas de Aquisição](#taxas-de-aquisição)
4. [Gravação no SD](#gravação-no-sd)
5. [Alertas do Buzzer](#alertas-do-buzzer)
6. [Protocolo do Pitot (RS485)](#protocolo-do-pitot-rs485)
7. [Câmera — Runcam Split-H](#câmera--runcam-split-h)
8. [Debug Serial](#debug-serial)
9. [Build e Ambientes](#build-e-ambientes)
10. [Configurações Ajustáveis](#configurações-ajustáveis)
11. [Estrutura do Repositório](#estrutura-do-repositório)

---

## Hardware

### Microcontrolador

| Item | Detalhe |
|------|---------|
| Placa | ESP32 DevKit |
| Núcleos | 2× Xtensa LX6 @ 240 MHz |
| Framework | Arduino + FreeRTOS |

### Sensores

| Sensor | Interface | Endereço / Pinos | Função |
|--------|-----------|-----------------|--------|
| MS5611 (GY-63) | I2C | `0x76` | Barômetro / altímetro |
| MPU9250 | I2C | `0x68` | IMU — acelerômetro + giroscópio |
| HX711 | GPIO bit-bang | DAT=19, CLK=18 | Célula de carga |
| MS4525DO (Pitot) | RS485 via UART2 | RX=16, TX=17, EN=15 | Pressão dinâmica / velocidade |

### Pinagem Completa

| GPIO | Função | Observação |
|------|--------|-----------|
| 4 | Buzzer | Saída digital |
| 32 | I2C SDA | MS5611 + MPU9250 |
| 33 | I2C SCL | 400 kHz |
| 35 | MPU9250 INT | Entrada digital |
| 25 | SPI SCK | SD Card |
| 26 | SPI MISO | SD Card |
| 27 | SPI MOSI | SD Card |
| 14 | SD CS | Chip select |
| 19 | HX711 DAT | Bit-bang |
| 18 | HX711 CLK | Bit-bang |
| 16 | RS485 RX | UART2 |
| 17 | RS485 TX | UART2 |
| 15 | RS485 EN | LOW = recepção |
| 21 | CAM\_TRIGGER | Runcam Split-H power |

### Barramentos

| Barramento | Velocidade | Dispositivos |
|-----------|-----------|-------------|
| I2C | 400 kHz | MS5611 + MPU9250 |
| SPI | Padrão ESP32 | SD Card |
| UART2 (RS485) | 115200 baud | Pitot STM32 |

---

## Arquitetura do Firmware

### Tarefas FreeRTOS

| Tarefa | Core | Prioridade | Período | Responsabilidade |
|--------|------|-----------|---------|-----------------|
| `TaskReadSensors` | 1 | 2 (alta) | 5 ms / 200 Hz | Lê todos os sensores e publica na fila |
| `TaskLogSD` | 0 | 1 | Contínuo + yield 5 ms | Drena a fila e grava no SD |
| `TaskAlerts` | 1 | 1 | Variável (vTaskDelay) | Buzzer e acionamento da câmera |

> `loop()` é deletado imediatamente via `vTaskDelete(NULL)` para liberar a stack da tarefa Arduino.

### Comunicação Entre Tarefas

```
TaskReadSensors (Core 1) ──[logQueue 200 itens]──► TaskLogSD (Core 0)
                         ──[dataMutex]──► currentData (leitura por TaskAlerts)
```

- **`logQueue`** (FreeRTOS Queue, 200 itens): desacopla produção (200 Hz) de consumo (SD com latência variável). O sensor task envia sem bloquear — se a fila estiver cheia, o item mais novo é descartado.
- **`dataMutex`** (FreeRTOS Mutex): protege a struct `currentData` (última leitura consolidada), acessada por `TaskAlerts` para verificar status do pitot.

### Fluxo de Startup

```
setup()
  ├── Inicializa I2C, SPI, UART2, sensores
  ├── Cria logQueue + dataMutex
  ├── Cria as 3 tarefas
  └── Retorna (loop() deletado)

TaskAlerts (500 ms após boot)
  ├── alertBootOK()          → 2 bips curtos
  ├── triggerCameraPower()   → CAM_TRIGGER LOW por 3 s (liga Runcam)
  ├── alertSensorFail(n)     → bips de erro para sensores falhos
  └── Loop: monitora pitot e dispara alertas

TaskLogSD (imediatamente)
  ├── SD.begin()
  ├── sdFindNextIndex()      → encontra próximo arquivo disponível
  ├── Abre /log_hXXX.csv
  └── Loop: drena fila → f.write() → flush a cada 2 s
```

---

## Taxas de Aquisição

| Sensor | Taxa real do hardware | Comportamento no firmware |
|--------|----------------------|--------------------------|
| MS5611 | ~450 Hz possível | Lido a cada ciclo (200 Hz), OSR\_LOW: ~2.2 ms bloqueante |
| MPU9250 | ~100 Hz (ODR interno padrão) | Cache: dado anterior repetido nos ciclos sem nova amostra |
| HX711 | **80 SPS** (RATE pin = HIGH fisicamente) | Cache: dado anterior repetido entre amostras (~12.5 ms) |
| Pitot MS4525DO | 100 Hz (STM32 transmite a 100 Hz) | Cache: dado anterior repetido entre mensagens |

> **Estratégia de cache:** quando um sensor não tem novo dado no ciclo de 5 ms, o último valor válido é propagado para a struct e para o CSV. O log nunca contém zeros espúrios por falta de dado.

**Tempo de ciclo em `TaskReadSensors` (budget de 5 ms):**

| Operação | Tempo estimado |
|----------|---------------|
| MS5611 `read()` @ OSR\_LOW | ~2.2 ms (bloqueante via `delayMicroseconds`) |
| MPU9250 `update()` via I2C @ 400 kHz | ~0.3 ms |
| HX711 `read()` (quando `is_ready()`) | ~1.0 ms (bit-bang) |
| Pitot Serial2 (não-bloqueante) | < 0.1 ms |
| **Total máximo** | **~3.6 ms** (folga de 1.4 ms) |

---

## Gravação no SD

### Nomeação dos Arquivos

```
/log_h000.csv   ← primeira hora do primeiro boot
/log_h001.csv   ← segunda hora (ou segundo boot)
/log_h002.csv   ← ...
```

- Ao ligar, `sdFindNextIndex()` varre o SD sequencialmente e abre o **primeiro índice livre** — nenhum arquivo anterior é sobrescrito.
- A cada hora de operação contínua, o arquivo atual é fechado (com flush) e um novo é aberto.
- O `millis()` registrado em cada linha continua crescendo normalmente, preservando a linha do tempo entre arquivos.

### Colunas do CSV

```
Tempo(ms), Altitude(m), Pressao(hPa),
AccelX, AccelY, AccelZ, GyroX, GyroY, GyroZ,
LoadCell, PitotTemp(C), PitotPressRaw, PitotOK
```

| Coluna | Unidade | Observação |
|--------|---------|-----------|
| `Tempo(ms)` | ms | `millis()` desde o boot |
| `Altitude(m)` | m | Calculada pela fórmula barométrica (ref: 1013.25 hPa) |
| `Pressao(hPa)` | hPa | Pressão absoluta do MS5611 |
| `AccelX/Y/Z` | g | Aceleração nos 3 eixos |
| `GyroX/Y/Z` | °/s | Velocidade angular nos 3 eixos |
| `LoadCell` | ADC raw | Valor bruto do HX711 (sem fator de escala) |
| `PitotTemp(C)` | °C | Temperatura do MS4525DO |
| `PitotPressRaw` | ADC raw | Pressão diferencial bruta do MS4525DO |
| `PitotOK` | 0/1 | `1` = dado válido, `0` = timeout ou erro |

### Política de Flush

- `f.write()` acumula dados no buffer interno do SD
- `f.flush()` é chamado a cada **2 segundos** (`LOG_FLUSH_MS`)
- O header de cada arquivo recebe flush imediato ao ser escrito

---

## Alertas do Buzzer

Todos os alertas são executados exclusivamente por `TaskAlerts` (sem concorrência no pino).

| Evento | Padrão de bips | Quando |
|--------|---------------|--------|
| Boot OK | 2 × curto (80 ms ON, 100 ms gap) | Uma vez, ao iniciar |
| MS5611 falhou na init | 1 × médio (180 ms) | Uma vez, após boot beep |
| MPU9250 falhou na init | 2 × médio (180 ms) | Uma vez, após boot beep |
| SD não montado | 3 × médio (180 ms) | Uma vez, após boot beep |
| Pitot offline ou erro | 3 × rápido (60 ms ON, 60 ms gap) | Repetido a cada 3 s enquanto pitot estiver ausente |

**Regra de detecção de falha do pitot:**  
O timestamp `lastPitotMs` é atualizado apenas quando uma linha CSV válida (não `-,-`) é recebida do STM32. Se `millis() - lastPitotMs > 2000 ms` (`PITOT_TIMEOUT_MS`), o pitot é considerado offline.

---

## Protocolo do Pitot (RS485)

O pitot é composto por um **STM32** lendo um sensor **MS4525DO** via I2C e transmitindo via UART a **100 Hz**.

### Modo 2 — CSV (padrão de fábrica do pitot)

| Estado | Formato transmitido | Exemplo |
|--------|-------------------|---------|
| Leitura válida | `Temperatura_C,Pressão_Raw\r\n` | `25.40,14300\r\n` |
| Falha do sensor | `-,-\r\n` | `-,-\r\n` |

### Conversões aplicadas no STM32 (informativo)

```
P_psi = -15.0 + (Raw_press - 1638) × 30.0 / 13107
P_pa  = P_psi × 6894.757
T_C   = Raw_temp × 200.0 / 2047 - 50.0
```

O BLINK recebe apenas `T_C` (já convertido) e `Raw_press` (bruto), e os grava diretamente no CSV.

> Detalhes completos do firmware STM32: [`docs/pitot_protocol.md`](docs/pitot_protocol.md)

---

## Câmera — Runcam Split-H

| Parâmetro | Valor |
|-----------|-------|
| Pino | GPIO 21 (`CAM_TRIGGER`) |
| Estado idle | HIGH (botão solto) |
| Acionamento | LOW por **3 segundos** (simula pressão do power button) |
| Momento | Imediatamente após o boot beep, dentro de `TaskAlerts` |

O acionamento é feito uma única vez no boot, bloqueando `TaskAlerts` por 3 s (os alertas de sensor são exibidos após esse período).

---

## Debug Serial

Para habilitar o preview do log no Serial Monitor:

```c
// src/main.cpp — seção CONFIGURAÇÕES
#define DEBUG_SERIAL         // comente esta linha para desativar
#define DEBUG_PRINT_HZ  5    // taxa máxima de exibição (Hz)
```

Saída no monitor (115200 baud):
```
[DBG] 1234,102.50,1013.25,0.0012,-0.0034,9.8100,...
```

> A taxa é limitada a `DEBUG_PRINT_HZ` Hz para não saturar a UART de 115200 baud com 200 linhas/s.

---

## Build e Ambientes

### Pré-requisitos

- [PlatformIO](https://platformio.org/) (extensão VS Code ou CLI)

### Ambientes

| Ambiente | Upload | Descrição |
|----------|--------|-----------|
| `esp32dev` | `pio run -e esp32dev -t upload` | **Firmware principal de voo** |
| `test_loadcell` | `pio run -e test_loadcell -t upload` | Teste isolado da célula de carga HX711 |

### Monitor Serial

```bash
pio device monitor   # 115200 baud (definido em platformio.ini)
```

### Dependências (gerenciadas automaticamente pelo PlatformIO)

| Biblioteca | Versão | Uso |
|-----------|--------|-----|
| `robtillaart/MS5611` | latest | Barômetro |
| `hideakitai/MPU9250` | ^0.4.8 | IMU |
| `bogde/HX711` | ^0.7.5 | Célula de carga |
| `adafruit/Adafruit BMP3XX Library` | ^2.1.2 | (disponível, não usado no firmware principal) |

---

## Configurações Ajustáveis

Todas definidas no topo de [`src/main.cpp`](src/main.cpp):

| Constante | Padrão | Descrição |
|-----------|--------|-----------|
| `SENSOR_HZ` | `200` | Taxa de leitura dos sensores (Hz) |
| `LOG_FLUSH_MS` | `2000` | Intervalo de flush do SD (ms) |
| `PITOT_TIMEOUT_MS` | `2000` | Timeout para detectar pitot offline (ms) |
| `LOG_QUEUE_SIZE` | `200` | Capacidade da fila de gravação (itens) |
| `DEBUG_SERIAL` | definido | Comente para desativar preview no Serial |
| `DEBUG_PRINT_HZ` | `5` | Taxa de debug no Serial (Hz) |

---

## Estrutura do Repositório

```
BLINK Firmware/
├── src/
│   ├── main.cpp                  — Firmware principal de voo
│   └── test_loadcell.cpp         — Ambiente de teste isolado (env: test_loadcell)
├── docs/
│   ├── pitot_protocol.md         — Protocolo RS485 completo (STM32 + MS4525DO)
│   ├── tools/
│   │   ├── i2c_scanner.txt       — Scanner I2C para debug de hardware
│   │   └── unit_gy63.txt         — Teste unitário do barômetro GY-63
│   └── legacy/
│       ├── main_v1.txt           — Versão inicial do firmware (referência)
│       └── main_v2.txt           — Versão intermediária (referência)
├── include/                      — Headers globais (não utilizados atualmente)
├── lib/                          — Bibliotecas locais (não utilizadas atualmente)
├── test/                         — Testes PlatformIO nativos (não utilizados atualmente)
├── platformio.ini                — Configuração do projeto, ambientes e dependências
└── README.md                     — Esta documentação
```
