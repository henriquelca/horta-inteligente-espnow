/*
 * 03 - GATEWAY, ESP32 "A" (Receptor Local)
 * -----------------------------------------
 * Ponto de terminação da rede ESP-NOW (mesh por inundação em broadcast, da turma toda):
 *   1. ouve tudo no canal e lê cada mensagem como TEXTO JSON (formato do PDF):
 *        {"id":"24:0A:C4:00:01:10","cont":144,"v1":32.4,"v2":55.5,"hop":1}
 *   2. só fica com as mensagens dos sensores DA NOSSA EQUIPE (lista IDS_DA_EQUIPE,
 *      comparando o "id" = MAC do sensor de origem). As das outras equipes os
 *      nossos repetidores já repassam; aqui elas são só ignoradas;
 *   3. DESCARTA as cópias repetidas (a mesma mensagem chega direto do sensor e
 *      de novo por um ou mais repetidores);
 *   4. repassa cada mensagem UMA vez, BRUTA (o texto exatamente como chegou), ao
 *      ESP32 "B" pela UART2 (GPIO 16 = RX, GPIO 17 = TX, 115200) com Serial2.println().
 *
 * Por que dois ESP32? O "A" fica só no ESP-NOW (canal fixo) e o "B" fica só no
 * Wi-Fi. Assim o canal do roteador não interfere na rede ESP-NOW.
 *
 * LIGAÇÃO A <-> B:  A.GPIO17(TX) -> B.GPIO16(RX)
 *                   A.GPIO16(RX) <- B.GPIO17(TX)
 *                   A.GND        -- B.GND
 *
 * Biblioteca: ArduinoJson 7.x (Benoit Blanchon)
 */
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <ArduinoJson.h>

// ===================== CONFIGURAÇÃO DA EQUIPE =====================
#define CANAL_ESPNOW  1
#define PINO_LED      2
#define RX2           16
#define TX2           17
#define BAUD_UART     115200

// Sensores da NOSSA equipe: o "id" da mensagem precisa COMEÇAR com um destes textos
// (maiúsc./minúsc. tanto faz). Pode ser o MAC inteiro ou só o começo dele.
// Trocou a placa do sensor? Pegue o MAC novo no Monitor Serial do sensor e atualize aqui.
// Deixe só { nullptr } para aceitar TODOS os sensores (útil para depurar).
const char *IDS_DA_EQUIPE[] = {
  "88:57:21:8E:10:F0",   // Sensor 1 (horta)
  nullptr                // <- marca o fim da lista, não apague
};

// 1 = aceita mensagem que veio direto do sensor (hop 0).
// 0 = só aceita o que passou por pelo menos 1 repetidor. Use 0 no TESTE DE
//     ALCANCE do repetidor, para o gateway não "furar" o caminho ouvindo o
//     sensor diretamente quando ele estiver perto.
#define ACEITAR_DIRETO  1

// 0 = repassa ao B o texto exatamente como chegou ("dados brutos", como no PDF).
// 1 = acrescenta "rep" (MAC de quem entregou) e "rssi" (sinal do último salto, dBm),
//     úteis para analisar o teste de alcance.
#define ANEXAR_RSSI     0
// ==================================================================

#define TAM_MAX  250

typedef struct {
  uint16_t len;
  char     txt[TAM_MAX + 1];
  uint8_t  rep[6];
  int      rssi;
} Recebida;

// ------------- LED EXTERNO: 1 piscada = ENVIOU, 2 piscadas = RECEBEU -------------
// Ligação: GPIO 23 -> resistor 220~330 ohm -> perna longa (+) do LED; perna curta (-) no GND.
// Não bloqueia: os padrões entram numa fila curta e são tocados no loop(). Se chegar
// mensagem mais rápido do que dá para piscar (ex.: teste de estresse), o excesso é ignorado.
#define PINO_LED_EXT   23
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
    digitalWrite(PINO_LED_EXT, LOW);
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
  digitalWrite(PINO_LED_EXT, HIGH);
  extAceso = true;
  extProx = agora + EXT_ON_MS;
}
// ----------------------------------------------------------------------------------

// ---------- memória de mensagens já vistas (remove duplicadas) ----------
#define CACHE_N            128
#define CACHE_VALIDADE_MS  5000
struct Visto { uint32_t idHash; uint32_t cont; uint32_t ms; bool usado; };
Visto cache[CACHE_N];
int cacheProx = 0;

uint32_t hashTexto(const char *s) {           // FNV-1a, ignora maiúsc./minúsc.
  uint32_t h = 2166136261u;
  for (; *s; s++) { h ^= (uint8_t)tolower(*s); h *= 16777619u; }
  return h;
}

bool jaVisto(const char *id, uint32_t cont) {
  uint32_t agora = millis(), h = hashTexto(id);
  for (int i = 0; i < CACHE_N; i++) {
    if (cache[i].usado && agora - cache[i].ms < CACHE_VALIDADE_MS &&
        cache[i].cont == cont && cache[i].idHash == h) return true;
  }
  cache[cacheProx] = {h, cont, agora, true};
  cacheProx = (cacheProx + 1) % CACHE_N;
  return false;
}
// -------------------------------------------------------------------------

bool ehDaEquipe(const char *id) {
  if (IDS_DA_EQUIPE[0] == nullptr) return true;   // lista vazia = aceita todos
  for (int i = 0; IDS_DA_EQUIPE[i]; i++)
    if (strncasecmp(id, IDS_DA_EQUIPE[i], strlen(IDS_DA_EQUIPE[i])) == 0) return true;
  return false;
}

QueueHandle_t fila;
volatile uint32_t total = 0, descartadas = 0;
uint32_t repassadas = 0, duplicadas = 0, diretasIgnoradas = 0, outrasEquipes = 0, invalidas = 0;
uint32_t ledApagarEm = 0;

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void aoReceber(const esp_now_recv_info_t *info, const uint8_t *dados, int len) {
  const uint8_t *mac = info->src_addr;
  int rssi = info->rx_ctrl ? info->rx_ctrl->rssi : 0;
#else
void aoReceber(const uint8_t *mac, const uint8_t *dados, int len) {
  int rssi = 0;
#endif
  if (len <= 0 || len > TAM_MAX) { descartadas++; return; }
  Recebida r;
  r.len = len;
  memcpy(r.txt, dados, len);
  r.txt[len] = '\0';
  memcpy(r.rep, mac, 6);
  r.rssi = rssi;
  total++;
  if (xQueueSend(fila, &r, 0) != pdTRUE) descartadas++;
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(BAUD_UART, SERIAL_8N1, RX2, TX2);
  pinMode(PINO_LED, OUTPUT);
  pinMode(PINO_LED_EXT, OUTPUT);
  fila = xQueueCreate(16, sizeof(Recebida));

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_channel(CANAL_ESPNOW, WIFI_SECOND_CHAN_NONE);

  if (esp_now_init() != ESP_OK) {
    Serial.println("Erro ao iniciar ESP-NOW. Reiniciando...");
    delay(2000);
    ESP.restart();
  }
  esp_now_register_recv_cb(aoReceber);

  uint8_t meu[6];
  esp_read_mac(meu, ESP_MAC_WIFI_STA);
  Serial.printf("\nGATEWAY A pronto. Meu MAC: %02X:%02X:%02X:%02X:%02X:%02X (canal %d)\n",
                meu[0], meu[1], meu[2], meu[3], meu[4], meu[5], CANAL_ESPNOW);
  Serial.printf("Aceita direto do sensor = %s | sensores da equipe:", ACEITAR_DIRETO ? "sim" : "nao");
  if (!IDS_DA_EQUIPE[0]) Serial.print(" TODOS");
  for (int i = 0; IDS_DA_EQUIPE[i]; i++) Serial.printf(" %s", IDS_DA_EQUIPE[i]);
  Serial.println();
}

void loop() {
  cuidarLedExterno();
  Recebida r;
  while (xQueueReceive(fila, &r, 0) == pdTRUE) {
    JsonDocument doc;
    if (r.txt[0] != '{' || deserializeJson(doc, r.txt) ||
        !doc["id"].is<const char *>() || doc["cont"].isNull()) { invalidas++; continue; }

    const char *id = doc["id"];
    uint32_t cont  = doc["cont"].as<uint32_t>();
    int hop        = doc["hop"] | 0;

    if (!ehDaEquipe(id))              { outrasEquipes++;    continue; }  // de outra equipe
    if (!ACEITAR_DIRETO && hop == 0)  { diretasIgnoradas++; continue; }
    if (jaVisto(id, cont))            { duplicadas++;       continue; }  // cópia já repassada
    ledExterno(2);   // recebeu mensagem nova pelo ESP-NOW

    char linha[TAM_MAX + 64];
#if ANEXAR_RSSI
    char rep[18];
    snprintf(rep, sizeof(rep), "%02X:%02X:%02X:%02X:%02X:%02X",
             r.rep[0], r.rep[1], r.rep[2], r.rep[3], r.rep[4], r.rep[5]);
    doc["rep"]  = rep;
    doc["rssi"] = r.rssi;
    serializeJson(doc, linha, sizeof(linha));
#else
    strlcpy(linha, r.txt, sizeof(linha));                 // dados brutos
    for (char *c = linha; *c; c++) if (*c == '\r' || *c == '\n') *c = ' ';   // 1 msg = 1 linha
#endif

    Serial2.println(linha);   // para o ESP32 "B" (o '\n' delimita a mensagem)
    ledExterno(1);            // enviou para o B pela UART
    repassadas++;
    Serial.printf("%s  (rssi %d)\n", linha, r.rssi);   // cópia para depuração

    digitalWrite(PINO_LED, HIGH);
    ledApagarEm = millis() + 40;
  }
  if (ledApagarEm && (int32_t)(millis() - ledApagarEm) >= 0) {
    digitalWrite(PINO_LED, LOW);
    ledApagarEm = 0;
  }

  static uint32_t ultimoResumo = 0;
  if (millis() - ultimoResumo > 30000) {
    ultimoResumo = millis();
    Serial.printf("[resumo] rx=%lu repassadas=%lu dup=%lu outras_equipes=%lu diretas_ignoradas=%lu invalidas=%lu desc=%lu\n",
                  (unsigned long)total, (unsigned long)repassadas, (unsigned long)duplicadas,
                  (unsigned long)outrasEquipes, (unsigned long)diretasIgnoradas,
                  (unsigned long)invalidas, (unsigned long)descartadas);
  }
  delay(1);
}
