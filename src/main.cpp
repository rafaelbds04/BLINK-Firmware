#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <FS.h>

// Bibliotecas dos Sensores
#include "MS5611.h"   // GY-63 Barômetro
#include <MPU9250.h>  // IMU
#include <HX711.h>    // Célula de carga

// ==========================================
// DEFINIÇÃO DE PINOS
// ==========================================

// I2C (MPU9250 & MS5611)
#define I2C_SDA 32
#define I2C_SCL 33
#define MPU_INT 35

// SPI & Adafruit MicroSD (PID 254)
#define SPI_SCK 25
#define SPI_MISO 26
#define SPI_MOSI 27
#define SD_CS 14

// HX711 (Load Cell)
#define HX_DAT 19
#define HX_CLK 18

// RS485 (Pitot)
#define RS485_RX 16
#define RS485_TX 17
#define RS485_EN 15

// CÂMERAS
#define CAMM_TRIGGER 21

// ==========================================
// INSTANCIAÇÃO DAS CLASSES E VARIÁVEIS
// ==========================================
MS5611 ms5611(0x76);
MPU9250 mpu;
HX711 scale;

struct AvionicsData {
    float altitude;
    float pressure;
    float accelX, accelY, accelZ;
    float gyroX, gyroY, gyroZ;
    long loadCellRaw;
    float pitotTemp;  
    int pitotPress;   
};

AvionicsData currentData;
SemaphoreHandle_t dataMutex;

// Flags de status dos sensores I2C
bool baroReady = false;
bool mpuReady = false;

// ==========================================
// DECLARAÇÃO DAS TAREFAS
// ==========================================
void TaskReadSensors(void *pvParameters);
void TaskLogSD(void *pvParameters);

// ==========================================
// SETUP
// ==========================================
void setup() {
    Serial.begin(115200);
    Serial.println("Boot OK");

    // Inicializa Mutex do FreeRTOS
    dataMutex = xSemaphoreCreateMutex();

    // Configuração I2C
    Wire.begin(I2C_SDA, I2C_SCL);
    Wire.setClock(100000); // 100kHz para maior estabilidade

    // Configuração RS485 (Pitot) via Hardware Serial 2
    pinMode(RS485_EN, OUTPUT);
    digitalWrite(RS485_EN, LOW); // Modo de Recepção
    Serial2.begin(115200, SERIAL_8N1, RS485_RX, RS485_TX);
    Serial2.setTimeout(10); // Evita bloqueios longos de leitura

    // Inicialização do MPU9250
    if (!mpu.setup(0x68)) {
        Serial.println("ERRO: MPU9250 nao encontrado no 0x68.");
        mpuReady = false;
    } else {
        Serial.println("MPU9250 inicializado com sucesso.");
        mpuReady = true;
    }
    pinMode(MPU_INT, INPUT);

    // Inicialização do MS5611 (GY-63)
    if (!ms5611.begin()) {
        Serial.println("ERRO: MS5611 nao encontrado no endereco 0x76.");
        baroReady = false;
    } else {
        Serial.println("MS5611 inicializado com sucesso.");
        baroReady = true;
    }

    // Inicialização do HX711
    scale.begin(HX_DAT, HX_CLK);

    // Inicializa o barramento SPI e o Cartão SD
    SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI, SD_CS);

    // Criação das Tarefas do FreeRTOS
    xTaskCreatePinnedToCore(TaskReadSensors, "Leitura_Sensores", 4096, NULL, 2, NULL, 1);
    xTaskCreatePinnedToCore(TaskLogSD, "Gravacao_SD", 4096, NULL, 1, NULL, 0);
}

void loop() {
    // Exclui a task do loop principal para liberar memória
    vTaskDelete(NULL);
}

// ==========================================
// TAREFA 1: LEITURA DOS SENSORES (CORE 1)
// ==========================================
void TaskReadSensors(void *pvParameters) {
    for (;;) {
        if (xSemaphoreTake(dataMutex, portMAX_DELAY)) {
            
            // Leitura do MS5611
            if (baroReady) {
                ms5611.read();
                currentData.pressure = ms5611.getPressure(); // Retorna em hPa (mbar)
                
                // Cálculo de altitude usando a fórmula barométrica padrão (pressão de referência ao nível do mar = 1013.25)
                currentData.altitude = 44330.0 * (1.0 - pow(currentData.pressure / 1013.25, 0.1903));
            } else {
                currentData.pressure = 0.0;
                currentData.altitude = 0.0;
            }
            
            // Leitura MPU9250
            if (mpuReady) {
                if (mpu.update()) {
                    currentData.accelX = mpu.getAccX();
                    currentData.accelY = mpu.getAccY();
                    currentData.accelZ = mpu.getAccZ();
                    currentData.gyroX = mpu.getGyroX();
                    currentData.gyroY = mpu.getGyroY();
                    currentData.gyroZ = mpu.getGyroZ();
                }
            } else {
                currentData.accelX = 0.0; currentData.accelY = 0.0; currentData.accelZ = 0.0;
                currentData.gyroX = 0.0; currentData.gyroY = 0.0; currentData.gyroZ = 0.0;
            }
            
            // Leitura HX711
            if (scale.is_ready()) {
                currentData.loadCellRaw = scale.read();
            }
            
            // Leitura RS485 (Pitot)
            if (Serial2.available()) {
                String line = Serial2.readStringUntil('\n');
                line.trim(); 
                
                int commaIdx = line.indexOf(',');
                if (commaIdx > 0) {
                    String tempStr = line.substring(0, commaIdx);
                    String pressStr = line.substring(commaIdx + 1);
                    tempStr.trim();
                    pressStr.trim();
                    currentData.pitotTemp = tempStr.toFloat();
                    currentData.pitotPress = pressStr.toInt();
                }
            }
            
            xSemaphoreGive(dataMutex);
        }
        
        // Frequência de leitura
        vTaskDelay(pdMS_TO_TICKS(20)); 
    }
}

// ==========================================
// TAREFA 2: GRAVAÇÃO NO SD CARD (CORE 0)
// ==========================================
void TaskLogSD(void *pvParameters) {
    if (!SD.begin(SD_CS, SPI)) {
        Serial.println("ERRO: Falha ao montar SD!");
        vTaskDelete(NULL); 
    }
    
    Serial.println("SD montado com sucesso!");

    File dataFile = SD.open("/datalog.csv", FILE_APPEND);
    if (!dataFile) {
        Serial.println("ERRO: nao conseguiu criar/abrir datalog.csv");
        vTaskDelete(NULL);
    }
    
    if (dataFile.size() == 0) {
        dataFile.println("Tempo(ms),Altitude(m),Pressao(hPa),AccelX,AccelY,AccelZ,LoadCell,PitotTemp(C),PitotPress");
        dataFile.flush();
    }

    AvionicsData localData; 

    for (;;) {
        if (xSemaphoreTake(dataMutex, portMAX_DELAY)) {
            localData = currentData;
            xSemaphoreGive(dataMutex);
        }
            
        String logString = String(millis()) + "," + 
                           String(localData.altitude) + "," + 
                           String(localData.pressure) + "," + 
                           String(localData.accelX) + "," + 
                           String(localData.accelY) + "," + 
                           String(localData.accelZ) + "," + 
                           String(localData.loadCellRaw) + "," + 
                           String(localData.pitotTemp) + "," + 
                           String(localData.pitotPress);
        
        dataFile.println(logString);
        dataFile.flush(); 
        
        Serial.print("LOG SALVO: ");
        Serial.println(logString);
        
        // Frequência de gravação
        vTaskDelay(pdMS_TO_TICKS(50)); 
    }
}