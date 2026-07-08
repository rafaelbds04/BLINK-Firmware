// Teste isolado da célula de carga HX711
// Para compilar/gravar: pio run -e test_loadcell -t upload
// Para monitorar:       pio device monitor
//
// Comandos via Serial Monitor (115200 baud, line ending = NL):
//   t      → Tara  (zera o peso atual)
//   c<g>   → Calibra com <g> gramas  (ex: c500  para 500 g)
//   r      → Exibe um valor RAW bruto
//   s<n>   → Define amostras por leitura  (ex: s10, padrão 5)
//   ?      → Exibe este menu

#include <Arduino.h>
#include <HX711.h>

// ==========================================
// PINOS — mesmos do main.cpp
// ==========================================
#define HX_DAT  19
#define HX_CLK  18

// ==========================================
// CONFIGURAÇÃO
// ==========================================
#define READ_INTERVAL_MS  500   // Intervalo entre leituras (ms)

// Fator de calibração inicial — será sobrescrito pelo comando 'c'
// Ajuste manualmente se já souber o fator do seu sensor
float calibFactor = 1.0f;
int   numSamples  = 5;

HX711 scale;

// ==========================================
// HELPERS
// ==========================================
static void printMenu() {
    Serial.println("----------------------------------------");
    Serial.println(" Teste Celula de Carga — HX711");
    Serial.println("  t      → Tara (zera)");
    Serial.println("  c<g>   → Calibra com <g> gramas (ex: c500)");
    Serial.println("  r      → Leitura RAW unica");
    Serial.println("  s<n>   → Amostras por leitura (ex: s10)");
    Serial.println("  ?      → Este menu");
    Serial.println("----------------------------------------");
}

static void printStats() {
    // Coleta 20 amostras para calcular ruído (std dev aproximado)
    const int N = 20;
    float vals[N];
    float sum = 0;
    for (int i = 0; i < N; i++) {
        vals[i] = scale.get_units(1);
        sum += vals[i];
        delay(10);
    }
    float mean = sum / N;
    float var  = 0;
    for (int i = 0; i < N; i++) var += (vals[i] - mean) * (vals[i] - mean);
    float stddev = sqrtf(var / N);

    Serial.println("--- Estatisticas (20 amostras) ---");
    Serial.printf("  Media:  %.3f g\n", mean);
    Serial.printf("  StdDev: %.3f g  (ruido ±%.3f g)\n", stddev, 2 * stddev);
    Serial.println("----------------------------------");
}

// ==========================================
// SETUP
// ==========================================
void setup() {
    Serial.begin(115200);
    delay(200);

    printMenu();

    scale.begin(HX_DAT, HX_CLK);

    if (!scale.is_ready()) {
        Serial.println("[AVISO] HX711 nao respondeu. Verifique a fiacao.");
    }

    scale.set_scale(calibFactor);
    scale.tare();

    Serial.printf("[OK] Tara feita. Amostras/leitura: %d\n", numSamples);
    Serial.printf("[INFO] Fator de calibracao atual: %.4f\n", calibFactor);
}

// ==========================================
// LOOP
// ==========================================
void loop() {
    // --- Processa comandos Serial ---
    if (Serial.available()) {
        String cmd = Serial.readStringUntil('\n');
        cmd.trim();

        if (cmd == "t") {
            scale.tare();
            Serial.println("[TARA] Zerado com sucesso.");

        } else if (cmd.startsWith("c")) {
            float grams = cmd.substring(1).toFloat();
            if (grams <= 0) {
                Serial.println("[ERRO] Informe o peso em gramas. Ex: c500");
            } else {
                // Coleta 10 leituras para calcular o fator
                long raw = scale.get_value(10);
                if (raw == 0) {
                    Serial.println("[ERRO] Valor RAW zero — verifique o sensor.");
                } else {
                    calibFactor = (float)raw / grams;
                    scale.set_scale(calibFactor);
                    Serial.printf("[CAL] Novo fator: %.4f  (ref: %.1f g, raw: %ld)\n",
                                  calibFactor, grams, raw);
                    Serial.println("[CAL] Anote este fator no main.cpp se precisar.");
                    printStats();
                }
            }

        } else if (cmd == "r") {
            long raw = scale.read();
            Serial.printf("[RAW] %ld\n", raw);

        } else if (cmd.startsWith("s")) {
            int n = cmd.substring(1).toInt();
            if (n >= 1 && n <= 64) {
                numSamples = n;
                Serial.printf("[CFG] Amostras por leitura: %d\n", numSamples);
            } else {
                Serial.println("[ERRO] Use entre 1 e 64 amostras.");
            }

        } else if (cmd == "?") {
            printMenu();

        } else if (cmd.length() > 0) {
            Serial.printf("[ERRO] Comando desconhecido: '%s'\n", cmd.c_str());
        }
    }

    // --- Leitura contínua ---
    static uint32_t lastRead = 0;
    if (millis() - lastRead >= READ_INTERVAL_MS) {
        lastRead = millis();

        if (!scale.is_ready()) {
            Serial.println("[AVISO] HX711 nao pronto");
            return;
        }

        float weight = scale.get_units(numSamples);
        long  raw    = scale.get_value(1);

        Serial.printf("Peso: %8.2f g  |  %.4f kg  |  RAW: %ld  |  Fator: %.4f\n",
                      weight, weight / 1000.0f, raw, calibFactor);
    }
}
