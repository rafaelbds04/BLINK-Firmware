Este é um descritivo técnico estruturado do firmware, otimizado para que outra inteligência artificial compreenda a arquitetura, o fluxo de dados, a máquina de estados e as interfaces de hardware envolvidas no código.

---

### **1. Visão Geral do Sistema**

* **Ambiente:** Microcontrolador STM32 utilizando a biblioteca de abstração de hardware (HAL - *Hardware Abstraction Layer*).
* **Objetivo:** Aquisição de dados de um sensor de pressão e temperatura **MS4525DO** via barramento I2C, conversão de dados brutos (*raw*) em unidades físicas (PSI, Pascal, Celsius) e transmissão contínua via UART (Serial) a uma taxa de 100 Hz (10 ms).
* **Paradigma de Execução:** Loop infinito *non-blocking* (não-bloqueante) baseado em *polling* de *ticks* do sistema (`HAL_GetTick()`), substituindo atrasos bloqueantes (`HAL_Delay`).

### **2. Interfaces de Hardware**

* **I2C1 (Sensor):** Opera no endereço base `0x28`. Realiza leituras de 4 bytes por ciclo. Utiliza um *timeout* agressivo (5 ms) para evitar o travamento do microcontrolador em caso de desconexão física do sensor durante operações em alta velocidade.
* **USART1 (Telemetria):** Transmissão (*TX*) para envio de dados formatados e recepção (*RX*) por *polling* assíncrono para recebimento de comandos de configuração (mudança de modo de exibição).

### **3. Fluxo de Aquisição e Processamento (`MS4525_Read`)**

A função de leitura retorna um booleano (`uint8_t`: `1` para sucesso, `0` para falha) e executa as seguintes operações bit a bit e matemáticas sobre os 4 bytes lidos (`raw_data[0]` a `raw_data[3]`):

1. **Extração de Status:** Os 2 bits mais significativos (MSB) do Byte 0.
* Se `status == 3` (*Fault* interno do sensor), a função aborta e retorna `0`.


2. **Extração da Pressão Bruta:** 14 bits (restantes do Byte 0 acoplados ao Byte 1).
3. **Extração da Temperatura Bruta:** 11 bits (Byte 2 deslocado e acoplado aos 3 bits MSB do Byte 3).
4. **Cálculo Físico (Pressão Diferencial de 15 PSI):**
* Fórmula: $P_{psi} = -15.0 + \frac{(Raw_{press} - 1638) \times 30.0}{13107}$
* Conversão auxiliar para Pascal ($P_{pa} = P_{psi} \times 6894.757$).


5. **Cálculo Físico (Temperatura):**
* Fórmula: $T_{celsius} = \frac{Raw_{temp} \times 200.0}{2047} - 50.0$



### **4. Estruturação das Saídas (Telemetria UART)**

O sistema possui uma máquina de estados simples controlada pela variável global `view_mode`, que escuta a entrada UART (`1` ou `2`) para alternar a formatação da saída em tempo real.

#### **Modo 1: Visualização Humana (Detalhado)**

* **Gatilho:** Recebimento do caractere `'1'`.
* **Formato de Sucesso:** *String* concatenada com descritores.
* *Exemplo:* `Status: 0 | Pressao: 14.5000 PSI (99973.97 Pa) | Raw: 14300 | Temp: 25.4 oC\r\n`


* **Formato de Falha:** *String* de alerta descritiva.
* *Exemplo:* `Erro de leitura do sensor\r\n`



#### **Modo 2: Ingestão de Máquina (CSV) - *Default***

* **Gatilho:** Recebimento do caractere `'2'`.
* **Formato de Sucesso:** Valores separados por vírgula (`Temperatura_Celsius,Pressao_Raw\r\n`).
* *Exemplo:* `25.4,14300\r\n`


* **Formato de Falha:** Indicador nulo predefinido para tratamento de dados faltantes (*missing data*).
* *Exemplo:* `-,-\r\n`



### **5. Componentes Auxiliares**

* **Conversão Numérica *Customizada*:** Para evitar o peso computacional da biblioteca `<stdio.h>` (função `printf`) na rotina de interrupção ou no loop rápido, o código implementa suas próprias funções de conversão e envio UART (`UART_SendInt`, `UART_SendFloat`, `UART_SendString`, `UART_SendHex8`). A função `UART_SendFloat` trata separadamente a parte inteira e a fracionária do número.
* **Scanner I2C (`I2C_Scan`):** Função utilitária (não chamada no loop principal) projetada para varrer o barramento I2C e imprimir uma matriz hexadecimal pelo terminal de dispositivos conectados, usada para *debug* de hardware.