/*
 * 02 - NÓ REPETIDOR  (ESP32 DOIT Devkit V1)
 * -----------------------------------------
 * Repetidor de MESH POR INUNDAÇÃO (flooding) em ESP-NOW broadcast, compartilhado
 * com a turma: repassa as mensagens de QUALQUER equipe, não só as nossas.
 * Não precisa saber o MAC de ninguém:
 *   1. ouve tudo o que chega em broadcast no canal CANAL_ESPNOW;
 *   2. lê a mensagem como TEXTO JSON (formato do PDF):
 *        {"id":"24:0A:C4:00:01:10","cont":144,"v1":32.4,"v2":55.5,"hop":0}
 *   3. ignora mensagens que já viu (chave = id + cont);
 *   4. ignora mensagens que já deram MAX_SALTOS saltos;
 *   5. soma 1 no "hop" e retransmite em broadcast.
 * Os demais campos (e qualquer campo extra que outra equipe mande) seguem intactos.
 * O que não for JSON com "id" e "cont" é descartado (não dá para evitar loop sem eles).
 *
 * LED (GPIO 2): piscada curta = retransmitiu; piscada longa = erro ao transmitir.
 * (Em broadcast não existe confirmação de recebimento.)
 *
 * Biblioteca: ArduinoJson 7.x (Benoit Blanchon)
 */
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <ArduinoJson.h>

// ===================== CONFIGURAÇÃO DA EQUIPE =====================
#define CANAL_ESPNOW  1      // mesmo canal em TODOS os nós ESP-NOW (da turma toda)
#define MAX_SALTOS    4      // mensagens com hop >= isso não são mais repassadas
#define PINO_LED      2
// ==================================================================

#define TAM_MAX  250         // limite de payload do ESP-NOW
uint8_t MAC_BROADCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

typedef struct {
  uint16_t len;
  char     txt[TAM_MAX + 1];
} Pacote;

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

// ---------- memória de mensagens já vistas (evita loop infinito) ----------
// Chave = hash do id (texto) + cont. Guarda as últimas CACHE_N por CACHE_VALIDADE_MS:
// as cópias repetidas chegam em milissegundos, então 5 s é folga de sobra.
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
// ---------------------------------------------------------------------------

QueueHandle_t fila;   // o callback só enfileira; a decisão e o envio ficam no loop()
volatile uint32_t recebidas = 0, descartadas = 0, txOk = 0, txErro = 0;
volatile int ultimoStatus = -1;
uint32_t repassadas = 0, duplicadas = 0, saltosEsgotados = 0, invalidas = 0;
uint32_t ledApagarEm = 0;

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void aoReceber(const esp_now_recv_info_t *info, const uint8_t *dados, int len) {
#else
void aoReceber(const uint8_t *mac, const uint8_t *dados, int len) {
#endif
  if (len <= 0 || len > TAM_MAX) { descartadas++; return; }
  Pacote p;
  p.len = len;
  memcpy(p.txt, dados, len);
  p.txt[len] = '\0';
  recebidas++;
  if (xQueueSend(fila, &p, 0) != pdTRUE) descartadas++;
}

#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 3, 0)
void aoEnviar(const wifi_tx_info_t *info, esp_now_send_status_t status) {
#else
void aoEnviar(const uint8_t *mac, esp_now_send_status_t status) {
#endif
  if (status == ESP_NOW_SEND_SUCCESS) { txOk++;   ultimoStatus = 0; }
  else                                { txErro++; ultimoStatus = 1; }
}

void setup() {
  Serial.begin(115200);
  pinMode(PINO_LED, OUTPUT);
  pinMode(PINO_LED_EXT, OUTPUT);
  fila = xQueueCreate(16, sizeof(Pacote));
  randomSeed(esp_random());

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
  peer.channel = 0;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) {
    Serial.println("Erro ao adicionar o endereço de broadcast como peer");
  }

  uint8_t meu[6];
  esp_read_mac(meu, ESP_MAC_WIFI_STA);
  Serial.printf("\nREPETIDOR (flooding, JSON) pronto. Meu MAC: %02X:%02X:%02X:%02X:%02X:%02X (canal %d, max %d saltos)\n",
                meu[0], meu[1], meu[2], meu[3], meu[4], meu[5], CANAL_ESPNOW, MAX_SALTOS);
}

void loop() {
  cuidarLedExterno();
  Pacote p;
  while (xQueueReceive(fila, &p, 0) == pdTRUE) {
    JsonDocument doc;
    if (p.txt[0] != '{' || deserializeJson(doc, p.txt) ||
        !doc["id"].is<const char *>() || doc["cont"].isNull()) { invalidas++; continue; }

    const char *id = doc["id"];
    uint32_t cont  = doc["cont"].as<uint32_t>();
    int hop        = doc["hop"] | 0;

    if (jaVisto(id, cont))  { duplicadas++;      continue; }
    if (hop >= MAX_SALTOS)  { saltosEsgotados++; continue; }
    ledExterno(2);   // recebeu mensagem nova

    doc["hop"] = hop + 1;   // mais um salto (o resto da mensagem não muda)
    char out[TAM_MAX + 1];
    if (measureJson(doc) > TAM_MAX) { invalidas++; continue; }
    size_t n = serializeJson(doc, out, sizeof(out));

    // Espera aleatória curta: se houver vários repetidores, eles não
    // retransmitem todos no mesmo instante (o que causaria colisão).
    delay(random(1, 8));
    esp_now_send(MAC_BROADCAST, (uint8_t *)out, n);
    repassadas++;
    ledExterno(1);   // enviou (retransmitiu)

    if (cont % 50 == 0 || cont < 5) {
      Serial.printf("repassada %s | rx=%lu repass=%lu dup=%lu esgot=%lu invalid=%lu desc=%lu tx ok=%lu erro=%lu\n",
                    out, (unsigned long)recebidas, (unsigned long)repassadas, (unsigned long)duplicadas,
                    (unsigned long)saltosEsgotados, (unsigned long)invalidas, (unsigned long)descartadas,
                    (unsigned long)txOk, (unsigned long)txErro);
    }
  }

  uint32_t agora = millis();
  if (ultimoStatus >= 0) {
    digitalWrite(PINO_LED, HIGH);
    ledApagarEm = agora + (ultimoStatus == 0 ? 60 : 600);
    ultimoStatus = -1;
  }
  if (ledApagarEm && (int32_t)(agora - ledApagarEm) >= 0) {
    digitalWrite(PINO_LED, LOW);
    ledApagarEm = 0;
  }
  delay(1);
}
