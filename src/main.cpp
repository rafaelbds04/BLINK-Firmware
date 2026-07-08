#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <FS.h>
#include "MS5611.h"
#include <MPU9250.h>
#include <HX711.h>

// ==========================================
// PINOS
// ==========================================
#define BUZZER_PIN   4
#define I2C_SDA      32
#define I2C_SCL      33
#define MPU_INT      35
#define SPI_SCK      25
#define SPI_MISO     26
#define SPI_MOSI     27
#define SD_CS        14
#define HX_DAT       19
#define HX_CLK       18
#define RS485_RX     16
#define RS485_TX     17
#define RS485_EN     15
#define CAM_TRIGGER  21

// ==========================================
// CONFIGURAÇÕES
// ==========================================
#define SENSOR_HZ        200   // Taxa de leitura (Hz) — limitado pelo HX711 a 80 SPS (cache)
#define LOG_FLUSH_MS    2000   // Flush do SD a cada 2 s
#define PITOT_TIMEOUT_MS 2000  // Pitot offline após 2 s sem dado válido
#define LOG_QUEUE_SIZE   200   // Fila de gravação — 1 s de buffer a 200 Hz

// Comente a linha abaixo para desabilitar o preview do log no Serial Monitor
#define DEBUG_SERIAL
#define DEBUG_PRINT_HZ    5    // Taxa de exibição no Serial em modo debug (Hz)

// ==========================================
// STRUCTS
// ==========================================
struct AvionicsData {
    uint32_t timestamp;
    float    altitude;
    float    pressure;
    float    accelX, accelY, accelZ;
    float    gyroX,  gyroY,  gyroZ;
    long     loadCellRaw;
    float    pitotTempC;
    int      pitotPressRaw;
    bool     pitotValid;
};

struct SensorStatus {
    bool baroOk = false;
    bool mpuOk  = false;
    bool sdOk   = false;
};

// ==========================================
// GLOBAIS
// ==========================================
MS5611  ms5611(0x76);
MPU9250 mpu;
HX711   scale;

SensorStatus      sensorStatus;
QueueHandle_t     logQueue;
SemaphoreHandle_t dataMutex;

AvionicsData      currentData    = {};
volatile uint32_t lastPitotMs    = 0;  // Última recepção válida do pitot
static float      pitotTempCache = 0.0f;
static int        pitotRawCache  = 0;

// ==========================================
// DECLARAÇÕES
// ==========================================
void TaskReadSensors(void *pvParameters);
void TaskLogSD(void *pvParameters);
void TaskAlerts(void *pvParameters);
bool parsePitotCSV(const char *line, float &temp, int &rawPress);

// ==========================================
// BUZZER — chamado somente por TaskAlerts
// ==========================================
static void buzz(uint32_t onMs) {
    digitalWrite(BUZZER_PIN, HIGH);
    vTaskDelay(pdMS_TO_TICKS(onMs));
    digitalWrite(BUZZER_PIN, LOW);
}

static void beep(int n, uint32_t onMs = 80, uint32_t gapMs = 80) {
    for (int i = 0; i < n; i++) {
        buzz(onMs);
        if (i < n - 1) vTaskDelay(pdMS_TO_TICKS(gapMs));
    }
}

// 2 bips curtos = boot OK
static void alertBootOK()          { beep(2, 80, 100); }
// N bips médios = sensor N falhou  (1=baro, 2=MPU, 3=SD)
static void alertSensorFail(int n) { vTaskDelay(pdMS_TO_TICKS(300)); beep(n, 180, 100); }
// 3 bips rápidos = pitot com falha ou ausente
static void alertPitotFault()      { beep(3, 60, 60); }

// Simula pressão do botão de power da Runcam Split-H por 3 s
static void triggerCameraPower() {
    // digitalWrite(CAM_TRIGGER, LOW);
    // vTaskDelay(pdMS_TO_TICKS(3000));
    // digitalWrite(CAM_TRIGGER, LOW);
}

// ==========================================
// SETUP
// ==========================================
void setup() {
    Serial.begin(115200);
    pinMode(BUZZER_PIN, OUTPUT);
    digitalWrite(BUZZER_PIN, LOW);

    dataMutex = xSemaphoreCreateMutex();
    logQueue  = xQueueCreate(LOG_QUEUE_SIZE, sizeof(AvionicsData));

    Wire.begin(I2C_SDA, I2C_SCL);
    Wire.setClock(400000);  // 400 kHz — 4x mais rápido que o original

    // RS485 Pitot — modo CSV 100 Hz (pitot.MD §4, Modo 2)
    pinMode(RS485_EN, OUTPUT);
    digitalWrite(RS485_EN, LOW);
    Serial2.begin(115200, SERIAL_8N1, RS485_RX, RS485_TX);
    Serial2.setTimeout(5);

    sensorStatus.mpuOk = mpu.setup(0x68);
    Serial.printf("[%s] MPU9250\n", sensorStatus.mpuOk ? "OK" : "ERRO");
    pinMode(MPU_INT, INPUT);

    sensorStatus.baroOk = ms5611.begin();
    if (sensorStatus.baroOk) ms5611.setOversampling(OSR_LOW); // ~2.2 ms — equilibrio entre velocidade e ruído (±0.31 m)
    Serial.printf("[%s] MS5611\n", sensorStatus.baroOk ? "OK" : "ERRO");

    // Runcam Split-H — pino em HIGH = botão solto (idle)
    pinMode(CAM_TRIGGER, OUTPUT);
    digitalWrite(CAM_TRIGGER, HIGH);
    delay(3000);
    digitalWrite(CAM_TRIGGER, LOW);
    // pinMode(21, INPUT_PULLDOWN);
    // pinMode(CAM_TRIGGER, OUTPUT);
    pinMode(CAM_TRIGGER, INPUT);  // evita consumo de corrente no pino quando não usado

    scale.begin(HX_DAT, HX_CLK);
    SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI, SD_CS);

    xTaskCreatePinnedToCore(TaskReadSensors, "Sensores", 4096, NULL, 2, NULL, 1);
    xTaskCreatePinnedToCore(TaskLogSD,       "Gravacao", 8192, NULL, 1, NULL, 0);
    xTaskCreatePinnedToCore(TaskAlerts,      "Alertas",  2048, NULL, 1, NULL, 1);

    Serial.println("Sistema iniciado.");
}

void loop() {
    vTaskDelete(NULL);
}

// ==========================================
// PARSE CSV DO PITOT (pitot.MD §4, Modo 2)
//   Sucesso: "25.40,14300"
//   Falha:   "-,-"
// ==========================================
bool parsePitotCSV(const char *line, float &temp, int &rawPress) {
    if (!line || line[0] == '-') return false;
    char *end;
    temp = strtof(line, &end);
    if (*end != ',') return false;
    rawPress = (int)strtol(end + 1, nullptr, 10);
    return true;
}

// ==========================================
// TAREFA 1: LEITURA DOS SENSORES — CORE 1
// ==========================================
void TaskReadSensors(void *pvParameters) {
    const TickType_t period = pdMS_TO_TICKS(1000 / SENSOR_HZ);
    TickType_t xLastWake    = xTaskGetTickCount();
    lastPitotMs             = millis();  // Inicia o grace-period do pitot aqui

    for (;;) {
        AvionicsData d = {};
        d.timestamp = millis();

        // Barômetro MS5611
        if (sensorStatus.baroOk) {
            ms5611.read();
            d.pressure = ms5611.getPressure();
            d.altitude = 44330.0f * (1.0f - powf(d.pressure / 1013.25f, 0.1903f));
        }

        // IMU MPU9250 — cache evita zeros quando update() não tem dado novo (100 Hz interno vs 200 Hz task)
        static float cAccX=0,cAccY=0,cAccZ=0, cGyrX=0,cGyrY=0,cGyrZ=0;
        if (sensorStatus.mpuOk && mpu.update()) {
            cAccX = mpu.getAccX(); cAccY = mpu.getAccY(); cAccZ = mpu.getAccZ();
            cGyrX = mpu.getGyroX(); cGyrY = mpu.getGyroY(); cGyrZ = mpu.getGyroZ();
        }
        d.accelX = cAccX; d.accelY = cAccY; d.accelZ = cAccZ;
        d.gyroX  = cGyrX; d.gyroY  = cGyrY; d.gyroZ  = cGyrZ;

        // Célula de carga HX711 — cache evita zeros entre amostras (HX711 = 10 SPS, task = 100 Hz)
        static long loadCellCache = 0;
        if (scale.is_ready()) {
            loadCellCache = scale.read();
        }
        d.loadCellRaw = loadCellCache;

        // Pitot via RS485 — lê linha CSV sem bloquear
        if (Serial2.available()) {
            char buf[40];
            int len = Serial2.readBytesUntil('\n', buf, sizeof(buf) - 1);
            buf[len] = '\0';
            if (len > 0 && buf[len - 1] == '\r') buf[--len] = '\0';

            float t; int p;
            if (parsePitotCSV(buf, t, p)) {
                pitotTempCache = t;
                pitotRawCache  = p;
                lastPitotMs    = millis();
            }
            // "-,-" não atualiza lastPitotMs → timeout dispara após PITOT_TIMEOUT_MS
        }

        d.pitotTempC    = pitotTempCache;
        d.pitotPressRaw = pitotRawCache;
        d.pitotValid    = (millis() - lastPitotMs) < PITOT_TIMEOUT_MS;

        if (xSemaphoreTake(dataMutex, pdMS_TO_TICKS(2))) {
            currentData = d;
            xSemaphoreGive(dataMutex);
        }

        // Envia para fila sem bloquear (descarta se SD estiver atrasado)
        xQueueSend(logQueue, &d, 0);

        vTaskDelayUntil(&xLastWake, period);
    }
}

// ==========================================
// TAREFA 2: GRAVAÇÃO NO SD CARD — CORE 0
// Cria um arquivo por hora: /log_h000.csv, /log_h001.csv, ...
// O millis() no CSV preserva a linha do tempo contínua entre arquivos.
// ==========================================
// Varre o SD e retorna o menor índice de arquivo que ainda não existe.
// Garante que cada boot continue de onde o anterior parou.
static uint16_t sdFindNextIndex() {
    uint16_t h = 0;
    char fname[20];
    while (h < 9999) {
        snprintf(fname, sizeof(fname), "/log_h%03u.csv", h);
        if (!SD.exists(fname)) break;
        h++;
    }
    return h;
}

static void sdWriteHeader(File &f) {
    f.print("Tempo(ms),Altitude(m),Pressao(hPa),"
            "AccelX,AccelY,AccelZ,GyroX,GyroY,GyroZ,"
            "LoadCell,PitotTemp(C),PitotPressRaw,PitotOK\n");
}

static bool sdOpenHourFile(File &f, uint16_t hour) {
    char fname[20];
    snprintf(fname, sizeof(fname), "/log_h%03u.csv", hour);
    f = SD.open(fname, FILE_APPEND);
    if (!f) {
        Serial.printf("[ERRO] Nao abriu %s\n", fname);
        return false;
    }
    if (f.size() == 0) {
        sdWriteHeader(f);
        f.flush();  // garante que o header chegue ao disco mesmo sem dados após
    }
    Serial.printf("[SD] Gravando em: %s\n", fname);
    return true;
}

void TaskLogSD(void *pvParameters) {
    sensorStatus.sdOk = SD.begin(SD_CS, SPI);
    if (!sensorStatus.sdOk) {
        Serial.println("[ERRO] SD nao montado!");
        vTaskDelete(NULL);
    }
    Serial.println("[OK] SD montado");

    uint16_t baseIndex = sdFindNextIndex();  // continua a partir do último arquivo existente
    Serial.printf("[SD] Proximo arquivo: h%03u\n", baseIndex);

    File     f;
    uint16_t fileHour  = 0xFFFF;  // sentinel: nenhum arquivo aberto
    uint32_t lastFlush = millis();
    char     lineBuf[200];
    AvionicsData d;

    for (;;) {
        // Rotação horária — índice = base do boot + hora decorrida desde o boot
        uint16_t newHour = (uint16_t)(baseIndex + millis() / 3600000UL);
        if (newHour != fileHour) {
            if (f) { f.flush(); f.close(); }
            fileHour = newHour;
            if (!sdOpenHourFile(f, fileHour)) {
                sensorStatus.sdOk = false;
                vTaskDelay(pdMS_TO_TICKS(5000));  // espera antes de tentar de novo
                continue;
            }
            sensorStatus.sdOk = true;
            lastFlush = millis();
        }

        // Timeout 0 = não-bloqueante: drena o que há agora e sai do while.
        // Com timeout > 0 o while nunca saía — o sensor task reenchia a fila
        // a cada 5 ms e o receive sempre retornava antes do timeout expirar.
        while (xQueueReceive(logQueue, &d, 0) == pdTRUE) {
            int n = snprintf(lineBuf, sizeof(lineBuf),
                "%lu,%.2f,%.2f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%ld,%.2f,%d,%d\n",
                (unsigned long)d.timestamp,
                d.altitude, d.pressure,
                d.accelX, d.accelY, d.accelZ,
                d.gyroX,  d.gyroY,  d.gyroZ,
                d.loadCellRaw, d.pitotTempC, d.pitotPressRaw,
                (int)d.pitotValid);
            if (n > 0 && n < (int)sizeof(lineBuf))
                f.write((uint8_t*)lineBuf, n);

#ifdef DEBUG_SERIAL
            static uint32_t lastDbgPrint = 0;
            if (millis() - lastDbgPrint >= (1000u / DEBUG_PRINT_HZ)) {
                Serial.print("[DBG] ");
                Serial.print(lineBuf);
                lastDbgPrint = millis();
            }
#endif
        }

        // Flush periódico — agora alcançável porque o while acima sai quando a fila esvazia
        if (millis() - lastFlush >= LOG_FLUSH_MS) {
            f.flush();
            lastFlush = millis();
        }

        // Cede o Core 0 por 5 ms — permite que o SD finalize operações internas
        // e dá tempo ao sensor task de encher a fila novamente
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

// ==========================================
// TAREFA 3: ALERTAS BUZZER — CORE 1
// ==========================================
void TaskAlerts(void *pvParameters) {
    vTaskDelay(pdMS_TO_TICKS(500));  // Aguarda estabilização do boot

    alertBootOK();
    // triggerCameraPower();  // Liga a Runcam Split-H logo após confirmar boot

    // Alerta de init: 1 bip = baro falhou, 2 = MPU, 3 = SD
    if (!sensorStatus.baroOk) alertSensorFail(1);
    if (!sensorStatus.mpuOk)  alertSensorFail(2);
    if (!sensorStatus.sdOk)   alertSensorFail(3);

    for (;;) {
        // lastPitotMs é volatile uint32_t — leitura atômica em ESP32 (sem mutex)
        bool pitotOk = (millis() - lastPitotMs) < PITOT_TIMEOUT_MS;

        if (!pitotOk) {
            alertPitotFault();
            vTaskDelay(pdMS_TO_TICKS(3000));  // 3 s entre alertas de pitot
        } else {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }
}
