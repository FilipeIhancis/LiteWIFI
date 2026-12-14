/****************************************************************************
 *  FIlipe ihancis Teixeira (filipeihancist@gmail.com) 
 *  Exemplo LiteWIFI: publicacao QoS 1 no broker publico hivemq
 ****************************************************************************/

// Bibliotecas
#include <Arduino.h>
#include "LiteWIFI.h"
#include "ESPEncrypt.h"

// Parametros wifi
static const char* WIFI_SSID   = "--";
static const char* WIFI_PASS   = "--";
static const char* MQTT_TOPIC  = "litewifi/ihancis_teste";

// Controle de intervalo de publicacao
static constexpr uint32_t PUBLISH_INTERVAL_MS = 30000UL;    // 30 segundos
uint32_t lastPublishMs = 0;

// criptografia
#define AES_KEY "7cc7f46dd4a82b10b23388c7eda6379b"
ESPEncrypt crypto(AES_KEY);

LiteWIFI wifi;


/*********************************************************************************************/
void configWifi() {
    // configuracao ideal para Gateway de baixo consumo:
    LiteWIFIConfig cfg;
    cfg.ssid                 = WIFI_SSID;
    cfg.password             = WIFI_PASS;
    cfg.mqttHost             = "broker.hivemq.com";
    cfg.mqttPort             = 1883;
    cfg.mqttMode             = LW_MQTT_ON_DEMAND;   // update() mantem so o Wi-Fi
    cfg.powerMode            = LW_POWER_ULTRA_ECO;  // MAX_MODEM + HT20 + TX 14 dBm + CPU 80 MHz
    cfg.wifiListenInterval   = 8;                   // Acorda RF a cada ~820 ms
    cfg.boostPowerOnTx       = true;                // Sobe p/ WIFI_PS_NONE so na hora de publicar
    cfg.destroyMqttOnIdle    = true;                // Libera task/RAM do ESP-MQTT em idle
    cfg.mqttIdleTimeoutMs    = 0;                   // 0 = fecha imediato (ou ex: 15000 p/ rajadas LoRa)
    cfg.cleanSession         = true;                // Gateway so publica (nao faz subscribe)
    cfg.enableNtp            = true;
    cfg.ntpTzInfo            = "BRT3";
    cfg.timestampFormat      = "%Y-%m-%dT%H:%M:%S-03:00";
    cfg.ntpServer1            = "time.google.com";
    cfg.ntpServer2            = "a.st1.ntp.br";
    cfg.ntpServer3            = "pool.ntp.org";
    wifi.setDebug(true);
    wifi.begin(cfg);
}
/*********************************************************************************************/
String injectTimestamp(const String& rawJson, const String& ts)
{
    if (ts.isEmpty()) return rawJson;

    String out = rawJson;
    out.trim();

    if (out.endsWith("}")) {
        out.remove(out.length() - 1);
        out.trim();
        if (!out.endsWith("{")) {
            out += ",";
        }
        out += "\"timestamp\":\"";
        out += ts;
        out += "\"}";
    }
    return out;
}
/*********************************************************************************************/
void setup()
{
  Serial.begin(115200);
  delay(500);

  configWifi();               // Inicializa config, debug e radio STA

  if (wifi.connectNetwork()) {
    wifi.syncTime(4000);      // aguarda sincronizacao inicial do NTP
  }
  Serial.println();
}

/*********************************************************************************************/
void loop()
{
  // mantem wifi saudavel e sem abrir sessão mqtt
  wifi.update();

  uint32_t now = millis();

  // publica no intervalo definido
  // OBS: substituir por logica de gateway, e.g: recebeu pacote LoRa, então publicar (bool)
  if ((uint32_t)(now - lastPublishMs) >= PUBLISH_INTERVAL_MS)
  {
        Serial.println("[APP] Tentativa de publicacao.");
        lastPublishMs = now;

        // Caso o boot tenha ocorrido offline, tenta sincronizar o NTP antes de montar o JSON
        if (!wifi.isTimeSynced() && wifi.isNetReady()) {
            wifi.syncTime(2000UL);
        }

        // JSON bruto simulando um pacote LoRa recebido
        String rawJson = "{\"id\":\"E01\",\"sens\":{\"temp_C\":23.5,\"umidade_perc\":62}}";

        // Obtem timestamp do RTC sincronizado via NTP e injeta no JSON
        String ts          = wifi.getTimestamp();
        String payloadJson = injectTimestamp(rawJson, ts);

        Serial.printf("[APP] Payload JSON: %s\n", payloadJson.c_str());

        String criptografado = crypto.encryptString(payloadJson);

        // Publica com QoS 1 + fragmentacao automatica
        if (!wifi.publishOnDemand(MQTT_TOPIC, criptografado)) {
            Serial.println("[APP] Erro de publicacao MQTT.");
            wifi.printLastError();
        } else {
            Serial.println("[APP] Publicacao OK (QoS 1)");
        }
  }
}