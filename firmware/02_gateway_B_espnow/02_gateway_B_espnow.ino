/*
 * 02 - GATEWAY, ESP32 "B" (Módulo ESP-NOW)  -  HORTA INTELIGENTE, turma 62, grupo 1
 * ---------------------------------------------------------------------------------
 * Participa da rede ESP-NOW da turma como RECEPTOR em broadcast:
 *   1. recebe os pacotes (struct msg da turma: id, timestamp, temperatura, umidade);
 *   2. fica só com os nós DO NOSSO GRUPO (lista IDS_DO_GRUPO, ex.: "62-1"); os pacotes dos
 *      outros grupos os nossos nós já retransmitem, aqui eles são ignorados;
 *   3. descarta as cópias repetidas (mesma regra dos nós: último timestamp de cada id);
 *   4. "serializa" a mensagem como string JSON (ArduinoJson) e envia pela Serial (UART2)
 *      para o ESP32 "A" (MQTT), uma mensagem por linha:
 *        {"id":"62-1","timestamp":123456,"luz":63.4,"altura":17.2,"rssi":-61}
 *      (luz = campo "temperatura" do pacote; altura = campo "umidade"; rssi = sinal recebido)
 *
 * Por que dois ESP32? Este fica só no ESP-NOW (canal fixo) e o "A" fica só no Wi-Fi.
 * Assim o canal do roteador não interfere na rede ESP-NOW.
 *
 * LIGAÇÃO B <-> A (115200 baud):  B.GPIO17 (TX) -> A.GPIO16 (RX)
 *                                 B.GPIO16 (RX) <- A.GPIO17 (TX)
 *                                 B.GND         -- A.GND
 *
 * LEDs: LED_TX (GPIO 23): 2 piscadas = recebeu mensagem nova do grupo; 1 = enviou ao A.
 *       LED_CONEXAO (GPIO 19): aceso = chegou mensagem do nosso grupo nos últimos 10 s.
 *
 * Biblioteca: ArduinoJson 7.x (Benoit Blanchon)
 */
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <ArduinoJson.h>

// ===================== CONFIGURAÇÃO DO GATEWAY =====================
#define CANAL_ESPNOW      1
#define PINO_LED          2
#define PINO_LED_TX       23
#define PINO_LED_CONEXAO  19
#define RX2               16
#define TX2               17
#define BAUD_UART         115200

// Nós do NOSSO grupo (o "id" tem que ser exatamente um destes).
// Deixe só { nullptr } para aceitar TODOS os nós da turma (útil para depurar).
const char *IDS_DO_GRUPO[] = {
  "62-1",
  nullptr               // <- marca o fim da lista, não apague
};
// ===================================================================

// ---------------- PACOTE COMUM DA TURMA (igual ao 01_no) ----------------
typedef struct {
  char  id[5];         // "62-1"
  int   timestamp;     // ms desde que o nó ligou
  float temperatura;   // horta: luminosidade (%)
  float umidade;       // horta: altura da planta (cm)
} msg_t;               // 20 bytes no ESP32
// --------------------------------------------------------------------------

typedef struct { msg_t m; int rssi; } Recebida;

// ------------- LED_TX: 1 piscada = ENVIOU, 2 piscadas = RECEBEU (não bloqueia) -------------
#define EXT_ON_MS      80
#define EXT_OFF_MS     150
#define EXT_PAUSA_MS   400
#define EXT_FILA       4
uint8_t  extFila[EXT_FILA];
uint8_t  extIni = 0, extQtd = 0, extRestam = 0;
bool     extAceso = false, extOcupado = false;
uint32_t extProx = 0;

void ledExterno(uint8_t vezes) {
  if (extQtd >= EXT_FILA) return;
  extFila[(extIni + extQtd) % EXT_FILA] = vezes;
  extQtd++;
}

void cuidarLedExterno() {
  uint32_t agora = millis();
  if (extOcupado && (int32_t)(agora - extProx) < 0) return;
  if (extAceso) {
    digitalWrite(PINO_LED_TX, LOW);
    extAceso = false;
    extRestam--;
    extProx = agora + (extRestam ? EXT_OFF_MS : EXT_PAUSA_MS);
    return;
  }
  if (!extRestam) {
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

// ------------- MENSAGEM NOVA? último timestamp de cada id (igual ao 01_no) -------------
#define MAX_NOS            32
#define VOLTA_REINICIO_MS  10000
struct Ultimo { char id[5]; int32_t ts; uint32_t vistoMs; bool usado; };
Ultimo tabela[MAX_NOS];

bool mensagemNova(const msg_t &m) {
  uint32_t agora = millis();
  int livre = -1, maisAntigo = 0;
  for (int i = 0; i < MAX_NOS; i++) {
    if (!tabela[i].usado) { if (livre < 0) livre = i; continue; }
    if (strncmp(tabela[i].id, m.id, sizeof(m.id)) == 0) {
      int32_t d = (int32_t)m.timestamp - tabela[i].ts;
      if (d > 0 || d < -VOLTA_REINICIO_MS) {
        tabela[i].ts = m.timestamp;
        tabela[i].vistoMs = agora;
        return true;
      }
      return false;
    }
    if (tabela[i].vistoMs < tabela[maisAntigo].vistoMs) maisAntigo = i;
  }
  int k = livre >= 0 ? livre : maisAntigo;
  memcpy(tabela[k].id, m.id, sizeof(m.id));
  tabela[k].ts = m.timestamp;
  tabela[k].vistoMs = agora;
  tabela[k].usado = true;
  return true;
}
// ------------------------------------------------------------------------------------

bool ehDoGrupo(const char *id) {
  if (IDS_DO_GRUPO[0] == nullptr) return true;   // lista vazia = aceita todos
  for (int i = 0; IDS_DO_GRUPO[i]; i++)
    if (strcmp(id, IDS_DO_GRUPO[i]) == 0) return true;
  return false;
}

QueueHandle_t fila;
volatile uint32_t total = 0, descartadas = 0;
uint32_t enviadasAoA = 0, copias = 0, outrosGrupos = 0;
uint32_t ultimoDoGrupoMs = 0, ledApagarEm = 0;

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void aoReceber(const esp_now_recv_info_t *info, const uint8_t *dados, int len) {
  int rssi = info->rx_ctrl ? info->rx_ctrl->rssi : 0;
#else
void aoReceber(const uint8_t *mac, const uint8_t *dados, int len) {
  int rssi = 0;
#endif
  if (len != sizeof(msg_t)) { descartadas++; return; }   // fora do formato da turma
  Recebida r;
  memcpy(&r.m, dados, sizeof(msg_t));
  r.m.id[sizeof(r.m.id) - 1] = '\0';
  r.rssi = rssi;
  total++;
  if (xQueueSend(fila, &r, 0) != pdTRUE) descartadas++;
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(BAUD_UART, SERIAL_8N1, RX2, TX2);
  pinMode(PINO_LED, OUTPUT);
  pinMode(PINO_LED_TX, OUTPUT);
  pinMode(PINO_LED_CONEXAO, OUTPUT);
  fila = xQueueCreate(32, sizeof(Recebida));

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_channel(CANAL_ESPNOW, WIFI_SECOND_CHAN_NONE);

  if (esp_now_init() != ESP_OK) {
    Serial.println("Erro ao iniciar ESP-NOW. Reiniciando...");
    delay(2000);
    ESP.restart();
  }
  esp_now_register_recv_cb(aoReceber);

  Serial.printf("\nGATEWAY B (ESP-NOW) pronto no canal %d. Nós do grupo:", CANAL_ESPNOW);
  if (!IDS_DO_GRUPO[0]) Serial.print(" TODOS");
  for (int i = 0; IDS_DO_GRUPO[i]; i++) Serial.printf(" %s", IDS_DO_GRUPO[i]);
  Serial.println();
}

void loop() {
  cuidarLedExterno();
  Recebida r;
  while (xQueueReceive(fila, &r, 0) == pdTRUE) {
    if (!ehDoGrupo(r.m.id))    { outrosGrupos++; continue; }
    if (!mensagemNova(r.m))    { copias++;       continue; }
    ultimoDoGrupoMs = millis();
    ledExterno(2);   // recebeu mensagem nova do grupo

    JsonDocument doc;
    doc["id"] = r.m.id;
    doc["timestamp"] = r.m.timestamp;
    if (isnan(r.m.temperatura)) doc["luz"] = nullptr;    else doc["luz"]    = serialized(String(r.m.temperatura, 2));
    if (isnan(r.m.umidade))     doc["altura"] = nullptr; else doc["altura"] = serialized(String(r.m.umidade, 2));
    doc["rssi"] = r.rssi;
    char linha[160];
    serializeJson(doc, linha, sizeof(linha));

    Serial2.println(linha);   // para o ESP32 "A" (o '\n' delimita a mensagem)
    ledExterno(1);            // enviou ao A
    enviadasAoA++;
    Serial.println(linha);    // cópia para depuração

    digitalWrite(PINO_LED, HIGH);
    ledApagarEm = millis() + 40;
  }

  digitalWrite(PINO_LED_CONEXAO, ultimoDoGrupoMs && millis() - ultimoDoGrupoMs < 10000);
  if (ledApagarEm && (int32_t)(millis() - ledApagarEm) >= 0) {
    digitalWrite(PINO_LED, LOW);
    ledApagarEm = 0;
  }

  static uint32_t ultimoResumo = 0;
  if (millis() - ultimoResumo > 30000) {
    ultimoResumo = millis();
    Serial.printf("[resumo] rx=%lu enviadas_ao_A=%lu copias=%lu outros_grupos=%lu fora_do_formato=%lu\n",
                  (unsigned long)total, (unsigned long)enviadasAoA, (unsigned long)copias,
                  (unsigned long)outrosGrupos, (unsigned long)descartadas);
  }
  delay(1);
}
