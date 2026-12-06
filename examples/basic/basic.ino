/****************************************************************************
 *  FIlipe ihancis Teixeira (filipeihancist@gmail.com) 
 *  Exemplo LiteWIFI: publicacao QoS 1 no broker publico hivemq
 ****************************************************************************/
#include <Arduino.h>
#include "LiteWIFI.h"

// Instancia da biblioteca
LiteWIFI wifi;

// Parametros wifi
static const char* WIFI_SSID   = "SSID_WIFI";
static const char* WIFI_PASS   = "SENHA_WIFI";
static const char* MQTT_TOPIC  = "litewifi/ihancis_teste";

// Controle de intervalo de publicacao
static constexpr uint32_t PUBLISH_INTERVAL_MS = 10000UL;    // 10s
uint32_t lastPublishMs = 0;

// criptografia
ESPEncrypt crypto(AES_KEY);
#define AES_KEY "7cc7f46dd4a82b10b23388c7eda6379b"


/*********************************************************************************************/
void configWifi()
{
    //  ativar (true) ou silenciar0 completamente (false) os logs de debug
    wifi.setDebug(true, &Serial);

    // Configuracao wifi
    LiteWIFIConfig cfg;                         // configuracao
    cfg.ssid         = WIFI_SSID;               // ssid do wifi
    cfg.password     = WIFI_PASS;               // senha do wifi
    cfg.mqttHost     = "broker.hivemq.com";     // broker publico
    cfg.mqttPort     = 1883;                    // porta (1883 = sem suporte SSL/TLS)
    cfg.useTls       = false;                   // Padrao sem TLS (usa-se espencrypt)
    cfg.maxChunkSize = 1200;                    // Mesmo limiar de fragmentacao da LiteGSM

    // seta as configuracoes na instancia/objeto da bib
    wifi.setConfig(cfg);

    // Inicializa Wi-Fi, conecta na rede e sessao mqtt
    if (wifi.beginOrResume()) {
        if (wifi.connectNetwork()) {
            wifi.mqttConnect();
        }
    }
    wifi.printDiagnostics(); // pode comentar
}

/*********************************************************************************************/
void setup() {
  Serial.begin(115200);
  delay(500);
  configWifi();     // inicia / config wifi
}

/*********************************************************************************************/
void loop()
{
  // loop de persistencia wifi e sessao mqtt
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
    if (wifi.publishSmart(MQTT_TOPIC, json)) {
      Serial.println("[APP] Pacote OK (QoS 1)");    // transmissao concluida com sucesso
    } else {

      Serial.printf("[APP] Falha no pacote: %s\n", wifi.lastError());       // informa erro no Mon Serial

      // outras possibilidades (lidar com erro - funcoes de autogerenciamento)
      //wifi.printLastError();
      // if (wifi.lastStatus() == LW_ERR_MQTT_PUBACK_TIMEOUT) { // acao de controle / autogerenciamento }
    }
  }
}