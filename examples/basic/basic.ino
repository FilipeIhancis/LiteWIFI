/****************************************************************************
 *  FIlipe ihancis Teixeira (filipeihancist@gmail.com) 
 *  Exemplo LiteWIFI: publicacao QoS 1 no broker publico hivemq
 ****************************************************************************/
#include <Arduino.h>
#include "LiteWIFI.h"

// Instancia da biblioteca
LiteWIFI wifi;

// Parametros wifi
static const char* WIFI_SSID   = "SEU_SSID_WIFI";
static const char* WIFI_PASS   = "SUA_SENHA_WIFI";
static const char* MQTT_TOPIC  = "litewifi/telemetria/esp32_teste";

// Controle de intervalo de publicacao
static constexpr uint32_t PUBLISH_INTERVAL_MS = 10000UL;    // 10s
uint32_t lastPublishMs = 0;

void setup()
{
  Serial.begin(115200);
  delay(500);

  //  ativar (true) ou silenciar0 completamente (false) os logs de debug
  wifi.setDebug(true, &Serial);

  // Configuracao wifi
  LiteWIFIConfig cfg;
  cfg.ssid         = WIFI_SSID;
  cfg.password     = WIFI_PASS;
  cfg.mqttHost     = "broker.hivemq.com";   // broker publico
  cfg.mqttPort     = 1883;
  cfg.useTls       = false;                 // Padrao sem TLS
  cfg.maxChunkSize = 1200;                  // Mesmo limiar de fragmentacao da LiteGSM

  wifi.setConfig(cfg);

  // Inicializa Wi-Fi, conecta na rede e sessao mqtt
  if (wifi.beginOrResume()) {
    if (wifi.connectNetwork()) {
      wifi.mqttConnect();
    }
  }
  wifi.printDiagnostics(); // pode comentar
}

void loop()
{
  wifi.update();

  uint32_t now = millis();

  // publica no intervalo definido
  if ((uint32_t)(now - lastPublishMs) >= PUBLISH_INTERVAL_MS)
  {
    lastPublishMs = now;

    // ver. estado do mqtt 
    if (!wifi.isMqttReady()) {
      Serial.println("[APP] Aguardando conexao MQTT via update()...");
      return; // sai do if aq
    }


    // gera json aleatorio para testar pub
    String json = "{\"id\":\"E01\",\"sens\":{\"temp_C\":23.5,\"umidade_perc\":62}}";

    // Publica com QoS 1
    // Se o payload exceder cfg.maxChunkSize (ex: payload criptografado extenso),
    // publishSmart fragmenta automaticamente no mesmo formato JSON da LiteGSM.
    
    bool ok = wifi.publishSmart(MQTT_TOPIC, json);

    if (ok) {
      Serial.printf("[APP] Pacote confirmado com PUBACK (QoS 1): %s\n",, json.c_str());
    } else {
      Serial.printf("[APP] Falha ao publicar pacote. Status: %s\n",, LiteWIFI::statusToString(wifi.getDiagnostics().lastStatus));
      wifi.printDiagnostics();
    }
  }
}