/*
 * 01 - NÓ DA REDE MESH  (ESP32 DOIT Devkit V1)  -  HORTA INTELIGENTE, turma 62, grupo 1
 * ------------------------------------------------------------------------------------
 * Todo nó faz parte da rede mesh descentralizada da turma (ESP-NOW em BROADCAST,
 * FF:FF:FF:FF:FF:FF, sem endereçamento fixo):
 *   - se TEM_SENSOR = 1: lê luminosidade (LDR) e altura da planta (ultrassom) e
 *     transmite a cada 2 s;
 *   - SEMPRE: retransmite as mensagens de OUTROS nós (de qualquer grupo) que ainda
 *     não tenha retransmitido, para ampliar o alcance da rede.
 * O mesmo firmware serve de REPETIDOR: grave com TEM_SENSOR 0.
 *
 * PACOTE (formato comum da turma, PDF 262): struct msg { id, timestamp, temperatura, umidade }
 *   - id        = "62-1" (código da turma + número do nó, sempre no formato 00-0);
 *   - timestamp = milissegundos desde que o nó ligou;
 *   - temperatura / umidade = os dois valores medidos. Na nossa horta:
 *         "temperatura" -> luminosidade (%)      "umidade" -> altura da planta (cm)
 *     (o nome dos campos não importa no rádio; importam os tipos, a ordem e o tamanho).
 *
 * MENSAGEM NOVA OU REPETIDA? ("verifiquem uma solução melhor" que o histórico de 20)
 *   Cada nó guarda só o ÚLTIMO timestamp de cada id. Chegou timestamp maior -> é nova:
 *   retransmite. Igual ou menor -> é cópia: descarta. Se o timestamp VOLTAR muito
 *   (mais de 10 s), o nó de origem reiniciou: aceita e recomeça daquele valor.
 *   Usa pouca memória (1 linha por nó da turma) e não depende do tamanho de um histórico.
 *
 * TESTE DE ESTRESSE (só com sensor): aperte BOOT (GPIO 0) -> 1000 mensagens com
 * intervalo aleatório de 100 a 200 ms. Ao terminar, o LED azul fica aceso fixo e o nó para
 * de mandar as próprias leituras (continua repetindo). EN/RESET volta ao normal.
 *
 * LEDs
 *   LED_TX       (GPIO 23): 1 piscada = enviou/retransmitiu; 2 piscadas = recebeu mensagem nova
 *   LED_CONEXAO  (GPIO 19): aceso = ouvindo a rede (chegou pacote válido nos últimos 10 s)
 *   LED azul da placa (GPIO 2): piscada curta = transmitiu; longa = erro ao transmitir
 *   Ligação de cada LED externo: GPIO -> resistor 220~330 ohm -> perna longa (+); perna curta (-) no GND.
 *
 * MONITOR SERIAL (115200), no lugar do display: mostra o ID do nó, os valores do sensor
 * e o status de propagação (recebidas, novas, retransmitidas e cópias descartadas):
 *   [62-1] ENVIO  ts=12034 luz=63.4% altura=17.2cm
 *   [62-1] RETRANSMITIDA 62-3 ts=8812 24.8 / 61.2 (rssi -58)
 *   [62-1] STATUS rede=OK rx=120 novas=40 retransmitidas=40 copias=75 proprias=5 fora_formato=0
 */
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>

// ===================== CONFIGURAÇÃO DO NÓ =====================
#define ID_NO            "62-1"   // turma 62, nó 1 (formato 00-0, definido com o professor)
#define TEM_SENSOR       1        // 1 = nó com sensores; 0 = só repetidor

#define CANAL_ESPNOW         1    // o MESMO canal em todos os nós da turma
#define INTERVALO_NORMAL_MS  2000
#define TOTAL_TESTE          1000
#define TESTE_MIN_MS         100
#define TESTE_MAX_MS         200

#define PINO_LED          2       // LED azul da placa
#define PINO_LED_TX       23      // LED externo de transmissão
#define PINO_LED_CONEXAO  19      // LED externo de conexão
#define PINO_BOTAO        0       // botão BOOT

// HORTA INTELIGENTE
//   SENSOR_REAL     -> LDR (luz) no GPIO 34 + HC-SR04 (altura) com TRIG 5 / ECHO 18
//   SENSOR_SIMULADO -> dados mockados (luz variando e planta "crescendo"), sem nada ligado
#define SENSOR_REAL      1
#define SENSOR_SIMULADO  2
#define TIPO_SENSOR      SENSOR_REAL

#define PINO_LDR          34     // tem que ser pino do ADC1 (32-39): o ADC2 não funciona com o rádio ligado
#define LDR_INVERTIDO     0      // 1 se o valor CAI quando tem mais luz (comum em módulos LDR com saída AO)
#define PINO_TRIG         5
#define PINO_ECHO         18     // HC-SR04 de 5 V: use divisor de tensão no ECHO (ex.: 1k + 2k) -> 3,3 V
#define ALTURA_SENSOR_CM  50.0   // distância do ultrassom até a TERRA do vaso (meça com régua)
#define DIST_MIN_CM       2.0    // o HC-SR04 não mede abaixo de ~2 cm
#define DIST_MAX_CM       400.0  // nem acima de ~4 m: fora disso a leitura é descartada
// ===============================================================

#if TEM_SENSOR
  #define ROTULO ID_NO          // como o nó aparece no Monitor Serial
#else
  #define ROTULO "REPETIDOR"
#endif

// ---------------- PACOTE COMUM DA TURMA (não mude tipos, ordem nem tamanhos) ----------------
// O PDF escreve "char* id", mas um ponteiro não pode ser mandado pelo rádio (iria o endereço de
// memória, não o texto). Por isso o id vai como vetor de 5 chars: "00-0" + '\0'.
typedef struct {
  char  id[5];         // "62-1"
  int   timestamp;     // ms desde que o nó ligou
  float temperatura;   // horta: luminosidade (%)
  float umidade;       // horta: altura da planta (cm)
} msg_t;               // 20 bytes no ESP32
// ----------------------------------------------------------------------------------------------

uint8_t MAC_BROADCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// ------------- LED_TX: 1 piscada = ENVIOU, 2 piscadas = RECEBEU (não bloqueia) -------------
// Os padrões entram numa fila curta e são tocados no loop(). Se chegar mensagem mais rápido do
// que dá para piscar (ex.: teste de estresse), o excesso é ignorado.
#define EXT_ON_MS      80     // tempo aceso de cada piscada
#define EXT_OFF_MS     150    // intervalo entre as piscadas de um mesmo padrão
#define EXT_PAUSA_MS   400    // pausa depois de cada padrão (separa "1" de "2")
#define EXT_FILA       4
uint8_t  extFila[EXT_FILA];
uint8_t  extIni = 0, extQtd = 0, extRestam = 0;
bool     extAceso = false, extOcupado = false;
uint32_t extProx = 0;

void ledExterno(uint8_t vezes) {        // chame só a partir do loop()
  if (extQtd >= EXT_FILA) return;       // fila cheia: ignora
  extFila[(extIni + extQtd) % EXT_FILA] = vezes;
  extQtd++;
}

void cuidarLedExterno() {
  uint32_t agora = millis();
  if (extOcupado && (int32_t)(agora - extProx) < 0) return;
  if (extAceso) {                        // fim do "aceso"
    digitalWrite(PINO_LED_TX, LOW);
    extAceso = false;
    extRestam--;
    extProx = agora + (extRestam ? EXT_OFF_MS : EXT_PAUSA_MS);
    return;
  }
  if (!extRestam) {                      // padrão anterior terminou
    extOcupado = false;
    if (!extQtd) return;
    extRestam = extFila[extIni];
    extIni = (extIni + 1) % EXT_FILA;
    extQtd--;
    extOcupado = true;
  }
  digitalWrite(PINO_LED_TX, HIGH);
  extAceso = true;
  extProx = agora + EXT_ON_MS;
}
// ----------------------------------------------------------------------------------

// ------------- MENSAGEM NOVA? último timestamp de cada id -------------
#define MAX_NOS            32       // nós diferentes que dá para acompanhar ao mesmo tempo
#define VOLTA_REINICIO_MS  10000    // timestamp voltou mais que isso = o nó de origem reiniciou
struct Ultimo { char id[5]; int32_t ts; uint32_t vistoMs; bool usado; };
Ultimo tabela[MAX_NOS];

bool mensagemNova(const msg_t &m) {
  uint32_t agora = millis();
  int livre = -1, maisAntigo = 0;
  for (int i = 0; i < MAX_NOS; i++) {
    if (!tabela[i].usado) { if (livre < 0) livre = i; continue; }
    if (strncmp(tabela[i].id, m.id, sizeof(m.id)) == 0) {
      int32_t d = (int32_t)m.timestamp - tabela[i].ts;
      if (d > 0 || d < -VOLTA_REINICIO_MS) {     // mais nova, ou o nó reiniciou
        tabela[i].ts = m.timestamp;
        tabela[i].vistoMs = agora;
        return true;
      }
      return false;                               // cópia (ou atrasada): descarta
    }
    if (tabela[i].vistoMs < tabela[maisAntigo].vistoMs) maisAntigo = i;
  }
  int k = livre >= 0 ? livre : maisAntigo;        // id novo: ocupa vaga livre ou a mais antiga
  memcpy(tabela[k].id, m.id, sizeof(m.id));
  tabela[k].ts = m.timestamp;
  tabela[k].vistoMs = agora;
  tabela[k].usado = true;
  return true;
}
// ----------------------------------------------------------------------

// ------------------------- recepção / estatísticas -------------------------
typedef struct { msg_t m; int rssi; } Recebida;
QueueHandle_t fila;   // o callback só enfileira; decisão, serial e retransmissão ficam no loop()
volatile uint32_t recebidas = 0, descartadas = 0, txOk = 0, txErro = 0;
volatile int ultimoStatus = -1;   // -1 nada, 0 ok, 1 falha
uint32_t novas = 0, copias = 0, proprias = 0, retransmitidas = 0;
uint32_t ultimoRxMs = 0;          // para o LED de conexão
uint32_t ultimoPrintRx = 0;
uint32_t ledApagarEm = 0;

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void aoReceber(const esp_now_recv_info_t *info, const uint8_t *dados, int len) {
  int rssi = info->rx_ctrl ? info->rx_ctrl->rssi : 0;
#else
void aoReceber(const uint8_t *mac, const uint8_t *dados, int len) {
  int rssi = 0;
#endif
  if (len != sizeof(msg_t)) { descartadas++; return; }   // não está no formato da turma
  Recebida r;
  memcpy(&r.m, dados, sizeof(msg_t));
  r.m.id[sizeof(r.m.id) - 1] = '\0';                      // garante texto terminado
  r.rssi = rssi;
  recebidas++;
  if (xQueueSend(fila, &r, 0) != pdTRUE) descartadas++;
}

// A assinatura mudou na versão 3.3 do core ESP32 do Arduino.
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 3, 0)
void aoEnviar(const wifi_tx_info_t *info, esp_now_send_status_t status) {
#else
void aoEnviar(const uint8_t *mac, esp_now_send_status_t status) {
#endif
  if (status == ESP_NOW_SEND_SUCCESS) { txOk++;   ultimoStatus = 0; }
  else                                { txErro++; ultimoStatus = 1; }
}

void transmitir(const msg_t &m) {
  if (esp_now_send(MAC_BROADCAST, (const uint8_t *)&m, sizeof(m)) == ESP_OK) ledExterno(1);
  else { txErro++; ultimoStatus = 1; }
}

// ----------------------------- sensores -----------------------------
#if TEM_SENSOR
float ultimoV1 = NAN, ultimoV2 = NAN;
uint32_t ultimaLeituraMs = 0;
int   ultimoLdrBruto = -1;        // 0..4095, só para calibração no Monitor Serial
float ultimaDistanciaCm = NAN;    // distância crua do ultrassom

#if TIPO_SENSOR == SENSOR_REAL
float lerLuzPercentual() {
  uint32_t soma = 0;
  for (int i = 0; i < 8; i++) soma += analogRead(PINO_LDR);   // média de 8 leituras
  ultimoLdrBruto = soma / 8;
  float pct = 100.0 * (soma / 8.0) / 4095.0;
  return LDR_INVERTIDO ? 100.0 - pct : pct;
}

float lerDistanciaCm() {
  float leituras[3];
  int n = 0;
  for (int i = 0; i < 3; i++) {
    digitalWrite(PINO_TRIG, LOW);  delayMicroseconds(2);
    digitalWrite(PINO_TRIG, HIGH); delayMicroseconds(10);
    digitalWrite(PINO_TRIG, LOW);
    unsigned long us = pulseIn(PINO_ECHO, HIGH, 30000);   // até ~5 m
    float cm = us * 0.0343 / 2.0;                         // som a ~343 m/s, ida e volta
    if (us > 0 && cm >= DIST_MIN_CM && cm <= DIST_MAX_CM) leituras[n++] = cm;
    delay(20);
  }
  if (n == 0) return NAN;
  for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++)   // mediana: descarta eco espúrio
    if (leituras[j] < leituras[i]) { float t = leituras[i]; leituras[i] = leituras[j]; leituras[j] = t; }
  return leituras[n / 2];
}
#endif

void lerSensores(float &v1, float &v2) {
#if TIPO_SENSOR == SENSOR_REAL
  // Lê no máximo a cada 1 s; no teste de estresse reaproveita a última leitura.
  if (ultimaLeituraMs == 0 || millis() - ultimaLeituraMs >= 1000) {
    ultimaLeituraMs = millis();
    ultimoV1 = lerLuzPercentual();
    float d = lerDistanciaCm();
    ultimaDistanciaCm = d;
    // Sem eco válido: mantém a última altura boa (se nunca houve, vai NaN -> null no JSON).
    if (isnan(d)) Serial.println("[AVISO] Ultrassom sem eco válido (confira ligação, divisor no ECHO e alcance)");
    else          ultimoV2 = max(0.0f, (float)(ALTURA_SENSOR_CM - d));
  }
#else
  // Luz: "dia" comprimido em 10 min, com ruído. Altura: começa em 8 cm e cresce 0,2 cm/min.
  float t = millis() / 1000.0;
  ultimoV1 = constrain(50.0 + 40.0 * sin(2 * PI * t / 600.0) + random(-20, 21) / 10.0, 0.0, 100.0);
  ultimoV2 = 8.0 + 0.2 * (t / 60.0) + random(-3, 4) / 10.0;
#endif
  v1 = ultimoV1;
  v2 = ultimoV2;
}

// Teste de estresse
bool     emTeste = false, testeConcluido = false;
uint32_t enviadosTeste = 0, enviadasTotal = 0, proximoEnvioMs = 0;

void enviarLeitura() {
  msg_t m = {};
  strlcpy(m.id, ID_NO, sizeof(m.id));
  m.timestamp = (int)millis();
  lerSensores(m.temperatura, m.umidade);
  transmitir(m);
  enviadasTotal++;

  if (!emTeste || enviadasTotal % 50 == 0) {
    Serial.printf("[%s] ENVIO  ts=%d luz=%.1f%% altura=%.1fcm", ID_NO, m.timestamp, m.temperatura, m.umidade);
#if TIPO_SENSOR == SENSOR_REAL
    Serial.printf("  [LDR bruto=%d  distancia=%.1fcm]", ultimoLdrBruto, ultimaDistanciaCm);
#endif
    Serial.printf("  (tx ok=%lu erro=%lu)\n", (unsigned long)txOk, (unsigned long)txErro);
  }
}

void iniciarTeste() {
  emTeste = true;
  testeConcluido = false;
  enviadosTeste = 0;
  proximoEnvioMs = millis() + 1000;
  digitalWrite(PINO_LED, LOW);
  Serial.printf("\n=== TESTE DE ESTRESSE: %d mensagens, intervalo %d-%d ms ===\n",
                TOTAL_TESTE, TESTE_MIN_MS, TESTE_MAX_MS);
}

void cuidarEnvios(uint32_t agora) {
  static uint32_t ultimoBotao = 0;
  if (digitalRead(PINO_BOTAO) == LOW && agora - ultimoBotao > 1000) {
    ultimoBotao = agora;
    iniciarTeste();
  }
  if (testeConcluido || (int32_t)(agora - proximoEnvioMs) < 0) return;
  enviarLeitura();
  if (!emTeste) { proximoEnvioMs = agora + INTERVALO_NORMAL_MS; return; }
  enviadosTeste++;
  proximoEnvioMs = agora + random(TESTE_MIN_MS, TESTE_MAX_MS + 1);
  if (enviadosTeste >= TOTAL_TESTE) {
    emTeste = false;
    testeConcluido = true;
    Serial.printf("=== TESTE CONCLUÍDO: %lu enviadas | transmissão: ok=%lu erro=%lu ===\n",
                  (unsigned long)enviadosTeste, (unsigned long)txOk, (unsigned long)txErro);
    digitalWrite(PINO_LED, HIGH);
  }
}
#endif   // TEM_SENSOR

// ---------------------- mensagens recebidas (mesh) ----------------------
void processarRecebidas() {
  Recebida r;
  while (xQueueReceive(fila, &r, 0) == pdTRUE) {
    ultimoRxMs = millis();                             // a rede está viva
#if TEM_SENSOR
    if (strcmp(r.m.id, ID_NO) == 0) { proprias++; continue; }   // eco da nossa própria mensagem
#endif
    if (!mensagemNova(r.m)) { copias++; continue; }    // já retransmitida antes
    novas++;
    ledExterno(2);                                     // recebeu mensagem nova

    delay(random(1, 8));   // espera curta aleatória: evita que vários nós retransmitam juntos
    transmitir(r.m);       // retransmite os mesmos bytes, sem alterar
    retransmitidas++;

    // No teste de estresse chegam ~10 msgs/s: imprime no máximo 1 por segundo.
    if (millis() - ultimoPrintRx > 1000) {
      ultimoPrintRx = millis();
      Serial.printf("[%s] RETRANSMITIDA %s ts=%d %.1f / %.1f (rssi %d)\n",
                    ROTULO, r.m.id, r.m.timestamp, r.m.temperatura, r.m.umidade, r.rssi);
    }
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PINO_LED, OUTPUT);
  pinMode(PINO_LED_TX, OUTPUT);
  pinMode(PINO_LED_CONEXAO, OUTPUT);
  pinMode(PINO_BOTAO, INPUT_PULLUP);
  randomSeed(esp_random());
  fila = xQueueCreate(32, sizeof(Recebida));

#if TEM_SENSOR && TIPO_SENSOR == SENSOR_REAL
  pinMode(PINO_TRIG, OUTPUT);
  pinMode(PINO_ECHO, INPUT);
  analogReadResolution(12);
#endif

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_channel(CANAL_ESPNOW, WIFI_SECOND_CHAN_NONE);

  if (esp_now_init() != ESP_OK) {
    Serial.println("Erro ao iniciar ESP-NOW. Reiniciando...");
    delay(2000);
    ESP.restart();
  }
  esp_now_register_recv_cb(aoReceber);
  esp_now_register_send_cb(aoEnviar);

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, MAC_BROADCAST, 6);
  peer.channel = 0;          // 0 = canal atual
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) Serial.println("Erro ao adicionar o endereço de broadcast como peer");

  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  Serial.printf("\nNÓ %s (%s) pronto. MAC %02X:%02X:%02X:%02X:%02X:%02X, canal %d, pacote de %u bytes\n",
                ID_NO, TEM_SENSOR ? "sensor + repetidor" : "só repetidor",
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], CANAL_ESPNOW, (unsigned)sizeof(msg_t));
#if TEM_SENSOR
  Serial.println("Aperte BOOT para iniciar o teste de estresse.");
#endif
}

void loop() {
  uint32_t agora = millis();
  cuidarLedExterno();
  processarRecebidas();
#if TEM_SENSOR
  cuidarEnvios(agora);
  bool fixo = testeConcluido;
#else
  bool fixo = false;
#endif

  bool redeOk = ultimoRxMs && agora - ultimoRxMs < 10000;
  digitalWrite(PINO_LED_CONEXAO, redeOk);

  // Status de propagação no Monitor Serial a cada 10 s (no lugar do display)
  static uint32_t ultimoStatusMs = 0;
  if (agora - ultimoStatusMs >= 10000) {
    ultimoStatusMs = agora;
    Serial.printf("[%s] STATUS rede=%s rx=%lu novas=%lu retransmitidas=%lu copias=%lu proprias=%lu fora_formato=%lu tx_erro=%lu\n",
                  ROTULO, redeOk ? "OK" : "SEM SINAL", (unsigned long)recebidas, (unsigned long)novas,
                  (unsigned long)retransmitidas, (unsigned long)copias, (unsigned long)proprias,
                  (unsigned long)descartadas, (unsigned long)txErro);
  }

  // LED azul: status da transmissão
  if (ultimoStatus >= 0 && !fixo) {
    digitalWrite(PINO_LED, HIGH);
    ledApagarEm = agora + (ultimoStatus == 0 ? 60 : 600);
    ultimoStatus = -1;
  }
  if (ledApagarEm && (int32_t)(agora - ledApagarEm) >= 0 && !fixo) {
    digitalWrite(PINO_LED, LOW);
    ledApagarEm = 0;
  }
  delay(1);
}
