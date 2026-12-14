/****************************************************************************
 *  Filipe Ihancis Teixeira (filipeihancist@gmail.com)
 *  LiteWIFI - Stack wifi + ESP-MQTT (api nativa esp-idf)
 *  tcp seguro + qos- 1
 ****************************************************************************/

#ifndef LITEWIFI_H
#define LITEWIFI_H

#include <Arduino.h>

#if !defined(ESP32)
  #error "LiteWIFI requer ESP32"
#endif

// inclusao de bibliotecas e apis do esp-idf
#include <WiFi.h>
#include <esp_idf_version.h>            // obter versao (anti bugs por causa de cores distintos)
#include <mqtt_client.h>                // uso da api direta (pubsubclient nao suporte qos1 )
#include <freertos/FreeRTOS.h>          // manipulacao direta no rtos
#include <freertos/event_groups.h>      // man
#include <freertos/semphr.h>

// limite maximo por pacote na camada TCP bruta auditada
// obs: valor consta na bibliografia (tannenbaum - redes de computadores)
#define LITEWIFI_TCP_MTU 1500

// estados da Maquina de Estados (FSM) gerenciada pelo update()
enum LiteWIFIState : uint8_t {
  LW_UNINITIALIZED = 0, 
  LW_SLEEPING,          // radio wifi desligado ou em preparo para modo deep-sleep
  LW_NET_DISCONNECTED,  // sem associacao wifi ou sem endereco IP valido
  LW_NET_READY,         // wifi + IP validos, aguardando sessao MQTT (  / socket tcp)
  LW_MQTT_READY,        // sessao MQTT ativa - pronto para publicacoes
  LW_RECOVERING         // em janela de backoff exponencial
};

// Modo de operacao da sessao MQTT no update()
enum LiteWIFIMqttMode : uint8_t {
  LW_MQTT_PERSISTENT = 0,           // Mantem Wi-Fi + MQTT sempre conectados
  LW_MQTT_ON_DEMAND                 // Mantem apenas Wi-Fi; MQTT conecta/desconecta sob demanda
};

// Perfis nativos de economia de energia (Espressif Modem-Sleep + RF + CPU)
enum LiteWIFIPowerMode : uint8_t {
  LW_POWER_PERFORMANCE = 0, // WIFI_PS_NONE, TX max (menor latencia, maior consumo/calor)
  LW_POWER_BALANCED,        // WIFI_PS_MIN_MODEM, HT20, TX 17 dBm (ideal p/ MQTT persistente)
  LW_POWER_ECO,             // WIFI_PS_MAX_MODEM + listen_interval, HT20, TX 14 dBm (Gateway LoRa)
  LW_POWER_ULTRA_ECO        // Igual ECO + CPU em 80 MHz (menor aquecimento e consumo)
};

// codigos de diagnostico operacional (camada anti falso-positivo)
// obs: baseado no LiteGSM (padronizacao das bibliotecas de rede / stack )
enum LiteWIFIStatus : uint8_t {
  LW_OK = 0,
  LW_ERR_SLEEPING,
  LW_ERR_WIFI_NOT_CONNECTED,
  LW_ERR_WEAK_SIGNAL,
  LW_ERR_INVALID_IP,
  LW_ERR_MQTT_NOT_STARTED,
  LW_ERR_MQTT_NOT_CONNECTED,
  LW_ERR_MQTT_OUTBOX_CONGESTED,
  LW_ERR_MQTT_PUB_FAILED,
  LW_ERR_MQTT_PUBACK_TIMEOUT,
  LW_ERR_PAYLOAD_TOO_LARGE,
  LW_ERR_TCP_NOT_CONNECTED,
  LW_ERR_TCP_CONNECT_FAILED,
  LW_ERR_TCP_SEND_FAILED,
  LW_ERR_TCP_SOCKET_BROKEN,
  LW_ERR_MEMORY_LOW
};

// estrutura unica de configuracao pelo user
struct LiteWIFIConfig
{
  // Credenciais Wi-Fi
  const char* ssid                 = "";        // SSID da rede wifi
  const char* password             = "";        // senha da rede wifi
  const char* hostname             = "";        // vazio = usa ClientID gerado
  int8_t      minRssi              = -88;       // limite minimo de sinal aceitavel (dBm)
  uint32_t    wifiConnectTimeoutMs = 20000UL;   // 
  bool        disablePowerSave     = true;      // WIFI_PS_NONE evita jitter/latencia em TCP e MQTT
  uint8_t     wifiHandshakeRetries = 3;         // Retentativas internas para erros transitorios

  // modo de sessao mqtt e gestao de energia
  LiteWIFIMqttMode  mqttMode             = LW_MQTT_PERSISTENT;
  LiteWIFIPowerMode powerMode            = LW_POWER_BALANCED;
  uint16_t          wifiListenInterval   = 5;        // Beacons em MAX_MODEM
  int8_t            wifiTxPowerDbm       = 19.5f;        // 0 = auto conforme powerMode; ou 2..20 dBm fixo
  bool              boostPowerOnTx       = true;     // sai do modem-sleep durante handshake/publish
  bool              destroyMqttOnIdle    = true;     // ON_DEMAND, encerra task ESP-MQTT ao desconectar
  uint32_t          mqttIdleTimeoutMs    = 0;        // ON_DEMAND: 0 = fecha imediato; >0 = fecha apos ociosidade

  const char* mqttHost             = "broker.hivemq.com";       // host broker mqtt (dominio)
  uint16_t    mqttPort             = 1883;                      // obs: porta padrao mqtt sem SSL/TLS
  const char* mqttUser             = "";
  const char* mqttPass             = "";
  const char* clientId             = "";       // vazio: "LiteWIFI_<MAC>" deterministico (pode passar MAC)
  uint16_t    keepAliveS           = 60;        // keep alive do socket
  uint8_t     pubTimeoutS          = 30;       // timeout maximo aguardando PUBACK (QoS 1)
  uint32_t    networkTimeoutMs     = 10000UL;  // timeout de operacoes de socket do ESP-MQTT
  bool        cleanSession         = false;    // mantem sessao persistente (checar LiteGSM, é equivalente)

  uint16_t    mqttBufferSize       = 4096;
  uint16_t    mqttTaskStack        = 6144;
  uint8_t     mqttTaskPrio         = 5;
  size_t      maxOutboxBytes       = 8192;

  // Suporte SSL/TLS (DESATIVADO NO LITEGSM POR PADRAO)
  bool        useTls                  = false;      // por padrao nao vamos utilizar TLS (usar ESPEncrypttt)
  const char* caCertPem               = nullptr;    // Certificado raiz PEM (padrao nullptr)
  const char* clientCertPem           = nullptr;    // mTLS certificado do cliente (padrao nullptr)
  const char* clientKeyPem            = nullptr;    // mTLS chave privada do cliente (padrao nullptr)
  bool        skipCertCommonNameCheck = false;

  // Estabilidade e monitoramento no update()
  uint32_t    healthCheckIntervalMs = 30000UL;
  bool        autoRecoverInUpdate   = true;

  // fragmentacao de aplicacao
  size_t      maxChunkSize          = 1200;

  // Relogio NTP (RTC interno ESP32)
  bool        enableNtp        = true;
  const char* ntpTzInfo        = "BRT3";
  const char* ntpServer1       = "a.st1.ntp.br";
  const char* ntpServer2       = "b.st1.ntp.br";
  const char* ntpServer3       = "pool.ntp.org";
  const char* timestampFormat  = "%Y-%m-%d %H:%M:%S";
};

// estrutura de telemetria e auditoria interna sem alocacao dinamica
struct LiteWIFIDiag
{
  LiteWIFIState  state                 = LiteWIFIState::LW_UNINITIALIZED;

  bool      wifiConnected         = false;
  bool      hasConnectedOnce      = false;
  int       rssi                  = -127;
  char      localIP[16]           = "0.0.0.0";
  bool      mqttStarted           = false;
  bool      mqttConnected         = false;
  bool      sessionPresent        = false;
  uint16_t  unexpectedDisconnects = 0;
  uint8_t   lastWifiReason        = 0;

  // Auditoria MQTT QoS 1
  int lastPubMsgId          = -1;
  int lastPubAckMsgId       = -1;
  int outboxSize            = 0;
  int lastMqttErrType       = 0;
  int lastConnectReturnCode = 0;
  int lastTlsErr            = 0;
  int lastSockErrno         = 0;

  // Auditoria TCP bruto seguro
  bool      tcpOpen         = false;
  uint32_t  tcpSentBytes    = 0;
  uint32_t  tcpAckBytes     = 0;
  uint32_t  tcpUnackedBytes = 0;

  // Memoria e energia ESP32
  uint32_t  freeHeap          = 0;
  uint32_t  minFreeHeap       = 0;
  bool      powerBoostActive  = false;

  bool timeSynced = false;

  LiteWIFIStatus lastStatus            = LiteWIFIStatus::LW_OK;
};

using WdtFeedCallback = void (*)();


class LiteWIFI
{
public:
  LiteWIFI();       // construtor da classe
  ~LiteWIFI();      // destrutor caso necessario (talvez gateway lora)

  // Configuracao, debug e watchdog (OBS: IMPORTANTE WATCHDOG PRINCIPALMENTE NO GATEWAY LORA)
  void setConfig(const LiteWIFIConfig& cfg);
  void setDebug(bool enabled, Stream* debugStream = &Serial);
  void setWdtCallback(WdtFeedCallback cb);

  // ajuste dinamico de modo MQTT e energia
  void setMqttMode(LiteWIFIMqttMode mode);
  LiteWIFIMqttMode getMqttMode() const { return _cfg.mqttMode; }
  void setPowerMode(LiteWIFIPowerMode mode);
  LiteWIFIPowerMode getPowerMode() const { return _cfg.powerMode; }
  void setPowerBoost(bool active);

  // Monitoramento nao bloqueante (chamar no loop())
  void update();

  // ciclo do wifi e modo de energia (des. radio)
  bool begin();
  bool begin(const LiteWIFIConfig& cfg);
  bool beginOrResume();
  bool connectNetwork(uint32_t netTimeoutMs = 0, bool forceReconnect = false);
  bool disconnectNetwork();
  bool sleep(bool disableRadio = true);
  bool wake();

  // sessao MQTT (ESP-MQTT)
  bool mqttConnect(const char* willTopic = nullptr,const char* willMsg= nullptr, uint8_t willQos = 1,bool willRetain = false);
  bool mqttDisconnect(bool destroyClient = false);
  bool isMqttReallyConnected();

  // Publicacao QoS 1 com confirmacao de PUBACK e fragmentacao inteligente
  bool publishQoS1(const char* topic, const char* payload, size_t len,bool retain = false, bool skipPreFlight = false);
  bool publishQoS1(const char* topic, const String& payload, bool retain = false, bool skipPreFlight = false);
  bool publishSmart(const char* topic, const String& payload, size_t maxChunkOverride = 0);
  bool publishOnDemand(const char* topic, const String& payload, bool keepSessionOpen = false, size_t maxChunkOverride = 0);

  // camada TCP segura
  bool tcpConnect(const char* host, uint16_t port, uint32_t timeoutMs = 10000UL);
  bool tcpDisconnect();
  bool checkTcpSocketOpen();
  bool checkTcpAckBuffer(uint32_t maxUnackedBytes = 1024);
  bool sendRawTcpChecked(const uint8_t* data, size_t len, uint32_t ackTimeoutMs = 15000UL);

  // verificacoes de estado e anti falso-positivo
  bool isNetReady()  const { return _state == LW_NET_READY || _state == LW_MQTT_READY; }
  bool isMqttReady() const { return _state == LW_MQTT_READY; }
  bool hasConnectedOnce() const { return _diag.hasConnectedOnce; }
  bool checkWiFi();
  bool checkSignal(int* outRssi = nullptr);
  bool checkIP(String* outIp = nullptr);
  LiteWIFIStatus preFlightCheck(bool checkMqtt = true, bool checkRawTcp = false);

  // Recuperacao de conexao
  bool recoverConnection();

  // deep sleep seguro no ESP32
  // obs: importante para preservar seg de fragmentos RTC no heap/RAM
  bool prepareForEspDeepSleep();
  static bool isWakingFromDeepSleep();
  uint32_t getRtcBootCount() const;

  // Diagnostico (desenvolverdor )
  int    getSignalQuality();
  String getLocalIP();
  const LiteWIFIDiag& getDiagnostics() const { return _diag; }
  void   printDiagnostics();

  //
  static const char* decodeWifiReason(uint8_t reason);
  static const char* decodeMqttConnectCode(int rc);
  static const char* decodeMqttErrorType(int errType);
  static const char* statusToString(LiteWIFIStatus st);
  static const char* stateToString(LiteWIFIState st);
  static const char* mqttModeToString(LiteWIFIMqttMode mode);
  static const char* powerModeToString(LiteWIFIPowerMode mode);

  // VERIFICACAO DE STATUS ETC pelo usaurio
  LiteWIFIStatus lastStatus() const { return _diag.lastStatus; }
  const char*    lastError()  const { return statusToString(_diag.lastStatus); }
  uint8_t        lastWifiReason() const { return _diag.lastWifiReason; }
  LiteWIFIState  state()      const { return _state; }
  const char*    stateStr()   const { return stateToString(_state); }
  void           printLastError(Stream* out = nullptr) const;

  // Relogio NTP / RTC interno
  bool   syncTime(uint32_t waitMs = 4000UL);
  bool   isTimeSynced() const;
  String getTimestamp(const char* fmtOverride = nullptr);

private:

  // EventGroup do FreeRTOS para sinc segura com a task ESP-MQTT
  static constexpr EventBits_t EVT_MQTT_CONNECTED    = (1 << 0);
  static constexpr EventBits_t EVT_MQTT_DISCONNECTED = (1 << 1);
  static constexpr EventBits_t EVT_MQTT_PUBACK       = (1 << 2);
  static constexpr EventBits_t EVT_MQTT_ERROR        = (1 << 3);
  static constexpr time_t MIN_VALID_EPOCH = 1704067200L; // 2024-01-01 UTC
  
  bool _ntpConfigured = false;

  static constexpr uint8_t PUBACK_RING_SIZE = 4;

  LiteWIFIConfig    _cfg;
  LiteWIFIDiag      _diag;
  Stream*           _dbg        = &Serial;
  bool              _debugMode  = false;
  WdtFeedCallback   _wdtCb      = nullptr;

  LiteWIFIState     _state          = LiteWIFIState::LW_UNINITIALIZED;
  bool              _isSleeping     = false;
  bool              _wifiEvtBound   = false;
  wifi_event_id_t   _wifiEventId    = 0;

  // Controle ctx wifi (elimina falsos positivos no boot)
  volatile bool     _wifiConnecting         = false;
  volatile bool     _expectingWifiDrop      = false;
  volatile bool     _expectingMqttDrop      = false;
  volatile bool     _wasWifiConnected       = false;
  volatile bool     _wifiDropDuringConnect  = false;
  volatile uint8_t  _connectDropReason      = 0;

  // controle de reconexao wifi assincrona no update()
  bool      _asyncWifiConnecting      = false;
  uint32_t  _asyncWifiStartMs         = 0;
  uint32_t  _asyncWifiRetryWaitUntil  = 0;
  uint8_t   _asyncWifiRetries         = 0;

  // controle de energia wifi
  bool      _powerBoostActive   = false;
  uint32_t  _savedCpuFreqMhz    = 0;
  uint32_t  _lastMqttActivityMs = 0;

  esp_mqtt_client_handle_t _mqttClient  = nullptr;
  EventGroupHandle_t       _mqttEvents  = nullptr;
  SemaphoreHandle_t        _logMutex    = nullptr;
  portMUX_TYPE             _spinlock    = portMUX_INITIALIZER_UNLOCKED;

  // Variaveis compartilhadas entre a task do ESP-MQTT e a task do usuario
  volatile bool     _mqttConnFlag                   = false;
  volatile int      _pubAckRing[PUBACK_RING_SIZE]   = {-1, -1, -1, -1};
  volatile uint8_t  _pubAckRingIdx                  = 0;

  // rastraemtnto ip e buffer da sessao mqtt ativa
  uint16_t  _activeMqttBufSz  = 0;
  char      _lastMqttIp[16]   = "0.0.0.0";

  // Socket TCP
  int _tcpSock = -1;

  // Contadores de recuperacao e seq dos fragmentos
  uint16_t    _failCount  = 0;
  uint16_t    _msgSeq     = 0;

  // temporizacao do update()
  uint32_t  _lastHealthCheckMs  = 0;
  uint32_t  _lastRecoveryTryMs  = 0;
  uint32_t  _recoveryBackoffMs  = 5000UL;

  // Strings da inst
  String  _resolvedClientId;
  String  _resolvedUri;
  String  _lwtTopic;
  String  _lwtMsg;

  // Callbacks
  void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info);
  static void mqttEventBridge(void* handlerArgs, esp_event_base_t base, int32_t eventId, void* eventData);
  void handleMqttEvent(esp_mqtt_event_handle_t event);

  // Metodos auxiliares
  void   setState(LiteWIFIState st);
  void   setDiagIp(const char* ipStr);
  void   clearPubAckRing();
  bool   consumePubAck(int msgId);
  void   safeDelay(uint32_t ms);
  void   logf(const char* fmt, ...);
  String buildDefaultClientId();
  String buildBrokerUri();
  void   startWifiAssociation();
  void   applyWifiPowerProfile(bool boostTx);
  void   applyCpuPowerProfile();
  bool   initMqttClient(const char* willTopic, const char* willMsg, uint8_t willQos, bool willRetain);
  void   destroyMqttClient();
  bool   configureSafeTcpSocket(int sock, uint32_t timeoutMs);
  static bool isTransientWifiReason(uint8_t reason);
};

#endif // LITEWIFI_H