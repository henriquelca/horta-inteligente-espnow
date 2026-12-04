/*
 * 03 - GATEWAY, ESP32 "A" (Módulo MQTT: Wi-Fi + MQTT)  -  HORTA INTELIGENTE, turma 62, grupo 1
 * --------------------------------------------------------------------------------------------
 * Lê as linhas JSON vindas do ESP32 "B" (ESP-NOW) pela UART2 (GPIO 16 RX / 17 TX,
 * 115200) e publica cada uma imediatamente no broker MQTT, em formato JSON, em:
 *     cps/<EQUIPE>/sensor/<id_do_no>        ex.: cps/62-1/sensor/62-1
 *     {"id":"62-1","timestamp":123456,"luz":63.4,"altura":17.2,"rssi":-61}
 *
 * - Ignora linhas que não começam com '{' (lixo de boot do ESP32 "B").
 * - Valida e reserializa o JSON com a biblioteca ArduinoJson (v7).
 * - Last Will and Testament em cps/<EQUIPE>/gateway/status:
 *     ao conectar publica "online" (retido); se cair, o broker publica "offline".
 * - Reconecta Wi-Fi e MQTT automaticamente.
 *
 * LED_CONEXAO (GPIO 19) e LED azul (GPIO 2):
 *                aceso fixo     = Wi-Fi e MQTT conectados
 *                pisca rápido   = sem Wi-Fi
 *                pisca devagar  = Wi-Fi ok, sem MQTT
 * LED_TX (GPIO 23): 2 piscadas = recebeu JSON do B; 1 piscada = publicou no broker.
 *
 * Bibliotecas (Gerenciador de Bibliotecas da IDE):
 *   - PubSubClient (Nick O'Leary)
 *   - ArduinoJson  (Benoit Blanchon) versão 7.x
 */
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <esp_mac.h>

// ===================== CONFIGURAÇÃO DA EQUIPE =====================
#define EQUIPE        "62-1"               // turma 62, grupo 1 (vai no tópico MQTT)
#define WIFI_SSID     "NOME_DA_REDE"
#define WIFI_SENHA    "SENHA_DA_REDE"
#define MQTT_SERVIDOR "broker.hivemq.com"  // ou o IP do seu Mosquitto
#define MQTT_PORTA    1883
#define MQTT_USUARIO  ""                   // vazio = sem autenticação
#define MQTT_SENHA    ""
// ==================================================================

#define PINO_LED   2
#define PINO_LED_CONEXAO  19
#define RX2        16
#define TX2        17
#define BAUD_UART  115200

const char *TOPICO_STATUS = "cps/" EQUIPE "/gateway/status";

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

WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);
String clientId;

char linha[512];
size_t tamLinha = 0;
uint32_t publicadas = 0, ignoradas = 0, perdidasSemConexao = 0;

// ---------------------------- Wi-Fi ----------------------------
uint32_t ultimaTentativaWifi = 0;
void cuidarWifi() {
  if (WiFi.status() == WL_CONNECTED) return;
  if (ultimaTentativaWifi && millis() - ultimaTentativaWifi < 10000) return;
  ultimaTentativaWifi = millis();
  Serial.printf("[WiFi] conectando a %s...\n", WIFI_SSID);
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_SENHA);
}

// ---------------------------- MQTT -----------------------------
uint32_t ultimaTentativaMqtt = 0;
void cuidarMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) return;
  if (ultimaTentativaMqtt && millis() - ultimaTentativaMqtt < 3000) return;
  ultimaTentativaMqtt = millis();

  Serial.printf("[MQTT] conectando a %s:%d como %s...\n", MQTT_SERVIDOR, MQTT_PORTA, clientId.c_str());
  const char *usuario = strlen(MQTT_USUARIO) ? MQTT_USUARIO : nullptr;
  const char *senha   = strlen(MQTT_SENHA)   ? MQTT_SENHA   : nullptr;
  // connect(id, user, pass, willTopic, willQos, willRetain, willMessage)
  if (mqtt.connect(clientId.c_str(), usuario, senha, TOPICO_STATUS, 1, true, "offline")) {
    mqtt.publish(TOPICO_STATUS, "online", true);
    Serial.println("[MQTT] conectado; status = online");
  } else {
    Serial.printf("[MQTT] falhou, rc=%d (nova tentativa em 3 s)\n", mqtt.state());
  }
}

// ----------------------------- LED -----------------------------
void cuidarLed() {
  bool wifiOk = WiFi.status() == WL_CONNECTED;
  bool estado;
  if (wifiOk && mqtt.connected()) estado = HIGH;
  else estado = (millis() / (wifiOk ? 500 : 100)) % 2;
  digitalWrite(PINO_LED, estado);
  digitalWrite(PINO_LED_CONEXAO, estado);
}

// ------------------- processamento de uma linha -------------------
void processarLinha(char *s) {
  while (*s == ' ' || *s == '\r' || *s == '\t') s++;   // tira espaços do início
  size_t n = strlen(s);
  while (n && (s[n - 1] == '\r' || s[n - 1] == ' ')) s[--n] = '\0';
  if (n == 0) return;
  if (s[0] != '{') { ignoradas++; return; }            // mensagens de boot etc.

  JsonDocument doc;
  DeserializationError erro = deserializeJson(doc, s);
  if (erro || !doc["id"].is<const char *>()) {
    ignoradas++;
    Serial.printf("[UART] JSON inválido (%s): %s\n", erro.c_str(), s);
    return;
  }

  ledExterno(2);   // recebeu mensagem válida do B pela UART

  String topico = String("cps/") + EQUIPE + "/sensor/" + doc["id"].as<const char *>();
  char payload[320];
  serializeJson(doc, payload, sizeof(payload));

  if (!mqtt.connected()) { perdidasSemConexao++; return; }
  if (mqtt.publish(topico.c_str(), payload)) {
    publicadas++;
    ledExterno(1);   // enviou (publicou no broker)
    if (publicadas % 50 == 1) Serial.printf("[MQTT] #%lu %s %s\n", (unsigned long)publicadas, topico.c_str(), payload);
  } else {
    perdidasSemConexao++;
  }
}

void lerUart() {
  while (Serial2.available()) {
    char c = Serial2.read();
    if (c == '\n') {
      linha[tamLinha] = '\0';
      processarLinha(linha);
      tamLinha = 0;
    } else if (tamLinha < sizeof(linha) - 1) {
      linha[tamLinha++] = c;
    } else {
      tamLinha = 0;   // linha grande demais: descarta
      ignoradas++;
    }
  }
}

void setup() {
  Serial.begin(115200);
  Serial2.setRxBufferSize(4096);   // segura as mensagens enquanto reconecta
  Serial2.begin(BAUD_UART, SERIAL_8N1, RX2, TX2);
  pinMode(PINO_LED, OUTPUT);
  pinMode(PINO_LED_CONEXAO, OUTPUT);
  pinMode(PINO_LED_EXT, OUTPUT);

  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char id[32];
  snprintf(id, sizeof(id), "cps-%s-gw-%02X%02X%02X", EQUIPE, mac[3], mac[4], mac[5]);
  clientId = id;

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  mqtt.setServer(MQTT_SERVIDOR, MQTT_PORTA);
  mqtt.setBufferSize(512);
  mqtt.setKeepAlive(15);
  mqtt.setSocketTimeout(5);

  Serial.printf("\nGATEWAY A (MQTT). Status em %s, dados em cps/%s/sensor/<id>\n", TOPICO_STATUS, EQUIPE);
}

void loop() {
  cuidarLedExterno();
  cuidarWifi();
  cuidarMqtt();
  mqtt.loop();
  lerUart();
  cuidarLed();

  static uint32_t ultimoResumo = 0;
  if (millis() - ultimoResumo > 30000) {
    ultimoResumo = millis();
    Serial.printf("[resumo] publicadas=%lu ignoradas=%lu perdidas_sem_conexao=%lu wifi=%d mqtt=%d\n",
                  (unsigned long)publicadas, (unsigned long)ignoradas, (unsigned long)perdidasSemConexao,
                  WiFi.status() == WL_CONNECTED, mqtt.connected());
  }
}
