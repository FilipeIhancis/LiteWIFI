/****************************************************************************
 *  Filipe Ihancis Teixeira (filipeihancist@gmail.com)
 *  LiteWIFI - Stack wifi + ESP-MQTT (api nativa esp-idf)
 *  tcp seguro + qos- 1
 ****************************************************************************/

// bibliotecas utilizadas
#include "LiteWIFI.h"
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <esp_system.h>
#include <esp_sleep.h>
#include <esp_wifi.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <lwip/tcp.h>
#include <sys/ioctl.h>

// garante RTC no heap/RAM bem validado
static constexpr uint32_t LITEWIFI_RTC_MAGIC = 0x57494649;      // "WIFI"
RTC_DATA_ATTR static struct {
  uint32_t magic;
  uint32_t bootCount;
  uint16_t msgSeq;
  uint16_t failCount;
} g_wifiRtcState = {0, 0, 0, 0};


LiteWIFI::LiteWIFI() {
  _mqttEvents = xEventGroupCreate();
  _logMutex   = xSemaphoreCreateMutex();
}

LiteWIFI::~LiteWIFI()
{
    tcpDisconnect();        // desconecta caso esteja firmado socket
    destroyMqttClient();    // remove client interno

    if (_wifiEvtBound) {
        WiFi.removeEvent(_wifiEventId);
        _wifiEvtBound = false;
    }
    if (_mqttEvents) {
        vEventGroupDelete(_mqttEvents);
        _mqttEvents = nullptr;
    }
    if (_logMutex) {
        vSemaphoreDelete(_logMutex);
        _logMutex = nullptr;
    }
}


void LiteWIFI::setConfig(const LiteWIFIConfig& cfg)
{
  _cfg = cfg;
  if (_cfg.clientId && strlen(_cfg.clientId) > 0) {
    _resolvedClientId = String(_cfg.clientId);          // config MAC
  } else {
    _resolvedClientId = buildDefaultClientId();
  }
  _resolvedUri = buildBrokerUri();
}

void LiteWIFI::setDebug(bool enabled, Stream* debugStream) {
    _debugMode = enabled;
    _dbg = debugStream ? debugStream : &Serial;
}


void LiteWIFI::setWdtCallback(WdtFeedCallback cb) {
    // obs: passar watchdog no .ino principal
    _wdtCb = cb;
}

void LiteWIFI::setMqttMode(LiteWIFIMqttMode mode) {
  _cfg.mqttMode = mode;
  logf("[LiteWIFI] Modo MQTT alterado para: %s\n", mqttModeToString(mode));
}

void LiteWIFI::setPowerMode(LiteWIFIPowerMode mode) {
  _cfg.powerMode = mode;
  applyCpuPowerProfile();
  applyWifiPowerProfile(_powerBoostActive);
  logf("[LiteWIFI] Perfil de energia alterado para: %s (CPU=%u MHz)\n", powerModeToString(mode), (unsigned)getCpuFrequencyMhz());
}

void LiteWIFI::setPowerBoost(bool active) {
  _powerBoostActive      = active;
  _diag.powerBoostActive = active;
  applyWifiPowerProfile(active);
}

void LiteWIFI::applyCpuPowerProfile()
{
  if (_savedCpuFreqMhz == 0) {
    _savedCpuFreqMhz = getCpuFrequencyMhz();
  }

  if (_cfg.powerMode == LW_POWER_ULTRA_ECO) {
    if (getCpuFrequencyMhz() != 80) {
      setCpuFrequencyMhz(80);
    }
  } else if (_savedCpuFreqMhz > 0 && getCpuFrequencyMhz() != _savedCpuFreqMhz) {
    setCpuFrequencyMhz(_savedCpuFreqMhz);
  }
}

void LiteWIFI::applyWifiPowerProfile(bool boostTx)
{
  if (_isSleeping || WiFi.getMode() == WIFI_OFF) return;

  // largura de banda: HT20 reduz consumo e interferencia nos modos economicos
  if (_cfg.powerMode != LW_POWER_PERFORMANCE) {
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
  }

  // define pot maxima de transmissao
  int8_t txQdbm = 78; // ~19.5 dBm (padrao esp32)

  if (_cfg.wifiTxPowerDbm >= 2 && _cfg.wifiTxPowerDbm <= 20) {
    txQdbm = (int8_t)(_cfg.wifiTxPowerDbm * 4);
  } else if (!boostTx) {
    switch (_cfg.powerMode) {
      case LW_POWER_PERFORMANCE: txQdbm = 78; break;  // 19.5 dBm
      case LW_POWER_BALANCED:    txQdbm = 68; break;  // 17.0 dBm
      case LW_POWER_ECO:
      case LW_POWER_ULTRA_ECO:   txQdbm = 56; break;  // 14.0 dBm
    }
  }
  esp_wifi_set_max_tx_power(txQdbm);

  // config modem-sleep nativo
  wifi_ps_type_t psType = WIFI_PS_NONE;
  if (!boostTx) {
    switch (_cfg.powerMode) {
      case LW_POWER_PERFORMANCE: psType = WIFI_PS_NONE;      break;
      case LW_POWER_BALANCED:    psType = WIFI_PS_MIN_MODEM; break;
      case LW_POWER_ECO:
      case LW_POWER_ULTRA_ECO:   psType = WIFI_PS_MAX_MODEM; break;
    }
  }
  esp_wifi_set_ps(psType);
}

void LiteWIFI::startWifiAssociation()
{
  const char* pass = (_cfg.password && strlen(_cfg.password) > 0) ? _cfg.password : nullptr;

  // configura credenciais sem connect automatico
  WiFi.begin(_cfg.ssid, pass, 0, nullptr, false);

  if ((_cfg.powerMode == LW_POWER_ECO || _cfg.powerMode == LW_POWER_ULTRA_ECO) &&
      _cfg.wifiListenInterval > 0) {
    wifi_config_t staCfg = {};
    if (esp_wifi_get_config(WIFI_IF_STA, &staCfg) == ESP_OK) {
      staCfg.sta.listen_interval = _cfg.wifiListenInterval;
      esp_wifi_set_config(WIFI_IF_STA, &staCfg);
    }
  }

  esp_wifi_connect();
}

void LiteWIFI::setState(LiteWIFIState st)
{
  LiteWIFIState prev;
  bool changed = false;

  // log ocorre fora do spinlock para nao bloquear interrupcoes
  portENTER_CRITICAL(&_spinlock);
  prev = _state;

  if (_state != st) {
    _state = st;
    _diag.state = st;
    changed = true;
  }
  portEXIT_CRITICAL(&_spinlock);

  if (changed)  logf("[LiteWIFI] [FSM] %s -> %s\n", stateToString(prev), stateToString(st));
}

void LiteWIFI::setDiagIp(const char* ipStr)
{
  const char* src = (ipStr && ipStr[0] != '\0') ? ipStr : "0.0.0.0";
  portENTER_CRITICAL(&_spinlock);
  strncpy(_diag.localIP, src, sizeof(_diag.localIP) - 1);
  _diag.localIP[sizeof(_diag.localIP) - 1] = '\0';
  portEXIT_CRITICAL(&_spinlock);
}

void LiteWIFI::clearPubAckRing()
{
  portENTER_CRITICAL(&_spinlock);
  for (uint8_t i = 0; i < PUBACK_RING_SIZE; i++)  _pubAckRing[i] = -1;
  _pubAckRingIdx = 0;
  portEXIT_CRITICAL(&_spinlock);
}

bool LiteWIFI::consumePubAck(int msgId)
{
  bool found = false;

  portENTER_CRITICAL(&_spinlock);

  for (uint8_t i = 0; i < PUBACK_RING_SIZE; i++) {
    if (_pubAckRing[i] == msgId) {
      _pubAckRing[i] = -1;
      found = true;
      break;
    }
  }
  portEXIT_CRITICAL(&_spinlock);
  return found;
}

void LiteWIFI::safeDelay(uint32_t ms) {
  // delay nao bloqueante
  uint32_t start = millis();
  while ((uint32_t)(millis() - start) < ms) {
    if (_wdtCb) _wdtCb();
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

void LiteWIFI::logf(const char* fmt, ...)
{
  if (!_debugMode || !_dbg) return;

  char buf[256];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);

  // Mutex com timeout curto -- lida com core0/1
  if (_logMutex && xSemaphoreTake(_logMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
    _dbg->print(buf);
    xSemaphoreGive(_logMutex);
  } else {
    _dbg->print(buf);
  }
}

String LiteWIFI::buildDefaultClientId() {
  uint64_t mac = ESP.getEfuseMac();     // endereço mac fisico (NIC esp32)
  char buf[32];
  snprintf(buf, sizeof(buf), "LiteWIFI_%04X%08X", (uint16_t)(mac >> 32), (uint32_t)mac);
  return String(buf);
}

String LiteWIFI::buildBrokerUri() {
  const char* scheme = _cfg.useTls ? "mqtts" : "mqtt";
  char uri[192];
  snprintf(uri, sizeof(uri), "%s://%s:%u", scheme, _cfg.mqttHost, _cfg.mqttPort);
  return String(uri);
}

bool LiteWIFI::isTransientWifiReason(uint8_t reason)
{
  switch (reason) {
    case 2:             // AUTH_EXPIRE (sessao antiga no AP / roteador)
    case 4:             // ASSOC_EXPIRE
    case 8:             // ASSOC_LEAVE
    case 15:            // 4WAY_HANDSHAKE_TIMEOUT
    case 200:           // BEACON_TIMEOUT
    case 201:           // NO_AP_FOUND
    case 202:           // AUTH_FAIL (pode ocorrer em handshake inicial ruidoso)
    case 203:           // ASSOC_FAIL
    case 204:           // HANDSHAKE_TIMEOUT
    case 205:           // CONNECTION_FAIL
      return true;
    default:
      return false;
  }
}

void LiteWIFI::onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info)
{
  switch (event)
  {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
    {
      IPAddress ip(info.got_ip.ip_info.ip.addr);
      char ipBuf[16];
      snprintf(ipBuf, sizeof(ipBuf), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
      setDiagIp(ipBuf);

      _diag.wifiConnected    = true;
      _diag.hasConnectedOnce = true;
      _diag.lastWifiReason   = 0;
      _wasWifiConnected      = true;
      _wifiDropDuringConnect = false;

      logf("[LiteWIFI] [EVT WIFI] IP obtido: %s (RSSI=%d dBm)\n",ipBuf, WiFi.RSSI());

      if (_state != LW_MQTT_READY && !_isSleeping)  setState(LW_NET_READY);
      break;
    }
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
    {
      uint8_t reason = info.wifi_sta_disconnected.reason;
      _diag.wifiConnected  = false;
      _diag.lastWifiReason = reason;
      setDiagIp("0.0.0.0");

      portENTER_CRITICAL(&_spinlock);
      _mqttConnFlag = false;
      portEXIT_CRITICAL(&_spinlock);
      _diag.mqttConnected = false;

      if (_mqttEvents) {
        xEventGroupClearBits(_mqttEvents, EVT_MQTT_CONNECTED);
        xEventGroupSetBits(_mqttEvents, EVT_MQTT_DISCONNECTED);
      }

      // Desconexao intencional (sleep, disconnectNetwork ou limpeza de boot)
      if (_isSleeping || _expectingWifiDrop) {
        _wasWifiConnected = false;
        break;
      }

      // Falha durante handshake de connectNetwork(): nao e queda inesperada
      if (_wifiConnecting) {
        _connectDropReason     = reason;
        _wifiDropDuringConnect = true;
        logf("[LiteWIFI] [EVT WIFI] Associacao interrompida (reason=%u: %s).\n",reason, decodeWifiReason(reason));
        break;
      }

      // Queda real de uma conexao que estava ativa
      if (_wasWifiConnected) {
        _wasWifiConnected = false;
        _diag.unexpectedDisconnects++;
        logf("[LiteWIFI] [EVT WIFI] Queda inesperada (reason=%u: %s).\n",reason, decodeWifiReason(reason));
        setState(LW_NET_DISCONNECTED);
      } else {
        // Evento residual do driver antes da primeira associacao valida
        logf("[LiteWIFI] [EVT WIFI] Aviso de boot/driver (reason=%u: %s) ignorado como queda.\n",reason, decodeWifiReason(reason));
      }
      break;
    }
    case ARDUINO_EVENT_WIFI_STA_LOST_IP:
      setDiagIp("0.0.0.0");
      if (!_isSleeping && !_expectingWifiDrop && _wasWifiConnected) {
        logf("[LiteWIFI] [EVT WIFI] IP perdido.\n");
        setState(LW_NET_DISCONNECTED);
      }
      break;
    default:
      break;
  }
}

void LiteWIFI::mqttEventBridge(void* handlerArgs, esp_event_base_t base, int32_t eventId, void* eventData) {
  (void)base;
  (void)eventId;
  LiteWIFI* self = static_cast<LiteWIFI*>(handlerArgs);

  if (self && eventData) self->handleMqttEvent(static_cast<esp_mqtt_event_handle_t>(eventData));
}

void LiteWIFI::handleMqttEvent(esp_mqtt_event_handle_t event)
{
  switch (event->event_id)
  {
    case MQTT_EVENT_BEFORE_CONNECT:
      logf("[LiteWIFI] [EVT MQTT] Iniciando handshake com %s...\n", _resolvedUri.c_str());
      break;

    case MQTT_EVENT_CONNECTED:
      portENTER_CRITICAL(&_spinlock);
      _mqttConnFlag = true;
      strncpy(_lastMqttIp, _diag.localIP, sizeof(_lastMqttIp) - 1);
      _lastMqttIp[sizeof(_lastMqttIp) - 1] = '\0';
      portEXIT_CRITICAL(&_spinlock);

      _diag.mqttConnected         = true;
      _diag.sessionPresent        = (event->session_present != 0);
      _diag.lastConnectReturnCode = 0;
      _diag.lastMqttErrType       = 0;
      _failCount = 0;

      logf("[LiteWIFI] [EVT MQTT] Conectado (session_present=%d).\n", event->session_present);
      setState(LW_MQTT_READY);

      if (_mqttEvents) {
        xEventGroupClearBits(_mqttEvents, EVT_MQTT_DISCONNECTED | EVT_MQTT_ERROR);
        xEventGroupSetBits(_mqttEvents, EVT_MQTT_CONNECTED);
      }
      break;

    case MQTT_EVENT_DISCONNECTED: {
      bool wasMqttConn = false;
      portENTER_CRITICAL(&_spinlock);
      wasMqttConn   = _mqttConnFlag;
      _mqttConnFlag = false;
      portEXIT_CRITICAL(&_spinlock);
      _diag.mqttConnected = false;

      logf("[LiteWIFI] [EVT MQTT] Desconectado do broker.\n");
      if (!_isSleeping && wasMqttConn && _state == LW_MQTT_READY) {
        _diag.unexpectedDisconnects++;
        setState(checkWiFi() ? LW_NET_READY : LW_NET_DISCONNECTED);
      }

      if (_mqttEvents) {
        xEventGroupClearBits(_mqttEvents, EVT_MQTT_CONNECTED);
        xEventGroupSetBits(_mqttEvents, EVT_MQTT_DISCONNECTED);
      }
      break;
    }
    case MQTT_EVENT_PUBLISHED:
      // Disparado exclusivamente quando o broker devolve o PUBACK em QoS 1
      portENTER_CRITICAL(&_spinlock);
      _pubAckRing[_pubAckRingIdx] = event->msg_id;
      _pubAckRingIdx = (_pubAckRingIdx + 1) % PUBACK_RING_SIZE;
      portEXIT_CRITICAL(&_spinlock);

      _diag.lastPubAckMsgId = event->msg_id;
      logf("[LiteWIFI] [EVT MQTT] PUBACK confirmado (msg_id=%d).\n", event->msg_id);
      if (_mqttEvents) {
        xEventGroupSetBits(_mqttEvents, EVT_MQTT_PUBACK);
      }
      break;

    case MQTT_EVENT_ERROR:
      if (event->error_handle)
      {
        _diag.lastMqttErrType       = (int)event->error_handle->error_type;
        _diag.lastConnectReturnCode = (int)event->error_handle->connect_return_code;
        _diag.lastTlsErr            = (int)event->error_handle->esp_tls_last_esp_err;
        _diag.lastSockErrno         = (int)event->error_handle->esp_transport_sock_errno;

        logf("[LiteWIFI] [EVT MQTT] ERRO: tipo=%d (%s) | rc=%d (%s) | tls=0x%X | errno=%d\n",
             _diag.lastMqttErrType,
             decodeMqttErrorType(_diag.lastMqttErrType),
             _diag.lastConnectReturnCode,
             decodeMqttConnectCode(_diag.lastConnectReturnCode),
             _diag.lastTlsErr,
             _diag.lastSockErrno);
      }
      if (_mqttEvents) {
        xEventGroupSetBits(_mqttEvents, EVT_MQTT_ERROR);
      }
      break;

    default:
      break;
  }
}

bool LiteWIFI::begin(const LiteWIFIConfig& cfg) {
  setConfig(cfg);
  return begin();
}

bool LiteWIFI::begin()
{
  // begin princiapl

  if (!_cfg.ssid || strlen(_cfg.ssid) == 0) {
    // ssid invlaido para nao entrar em loop
    logf("[LiteWIFI] ERRO: SSID nao configurado.\n");
    return false;
  }

  if (_resolvedClientId.isEmpty()) {
    _resolvedClientId = (_cfg.clientId && strlen(_cfg.clientId) > 0) ? String(_cfg.clientId) : buildDefaultClientId();
  }

  _resolvedUri = buildBrokerUri();
  _isSleeping = false;
  _asyncWifiConnecting     = false;
  _asyncWifiRetryWaitUntil = 0;

  // aplica frequencia da cpu
  applyCpuPowerProfile();

  // Registra listener passivo de eventos Wi-Fi apenas uma vez
  if (!_wifiEvtBound) {
    _wifiEventId = WiFi.onEvent(
      [this](WiFiEvent_t event, WiFiEventInfo_t info) {
        this->onWiFiEvent(event, info);
      }
    );
    _wifiEvtBound = true;
  }

  // Configura radio Wi-Fi em modo Station limpo (STA)
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false); // Controle pela FSM da bib
  WiFi.mode(WIFI_STA);

  // configura hostwifi
  const char* host = (_cfg.hostname && strlen(_cfg.hostname) > 0) ? _cfg.hostname : _resolvedClientId.c_str();
  WiFi.setHostname(host);

  // estabilização do driver sta
  safeDelay(100);
  applyWifiPowerProfile(false);
  
  //if (_cfg.disablePowerSave)    esp_wifi_set_ps(WIFI_PS_NONE);

  // Se e o primeiro boot e o radio nao esta associado, garante estado STA limpo
  // elimina falso positivo no primeiro boot por exemplo
  if (!_diag.hasConnectedOnce && WiFi.status() != WL_CONNECTED) {
    _expectingWifiDrop = true;
    WiFi.disconnect(false, true);
    safeDelay(100);
    _expectingWifiDrop = false;
  }

  _lastHealthCheckMs = millis();
  _lastRecoveryTryMs = millis();

  logf("[LiteWIFI] Radio Wi-Fi pronto | ClientID: %s | URI: %s | TLS: %s\n",_resolvedClientId.c_str(), _resolvedUri.c_str(), _cfg.useTls ? "ON" : "OFF");
  
  setState(checkWiFi() && checkIP() ? LW_NET_READY : LW_NET_DISCONNECTED);
  return true;
}

bool LiteWIFI::beginOrResume()
{
  if (isWakingFromDeepSleep()) {
    g_wifiRtcState.bootCount++;
    _msgSeq    = g_wifiRtcState.msgSeq;
    _failCount = g_wifiRtcState.failCount;
    logf("[LiteWIFI] Wakeup de Deep Sleep (boot #%lu | msgSeq=%u)\n",(unsigned long)g_wifiRtcState.bootCount, _msgSeq);
  } else {
    g_wifiRtcState.magic     = LITEWIFI_RTC_MAGIC;
    g_wifiRtcState.bootCount = 1;
    g_wifiRtcState.msgSeq    = 0;
    g_wifiRtcState.failCount = 0;
  }
  return begin();
}

bool LiteWIFI::connectNetwork(uint32_t netTimeoutMs, bool forceReconnect)
{
  if (_isSleeping) {
    logf("[LiteWIFI] connectNetwork bloqueado: em sleep.\n");
    return false;
  }

  // evita associacao assincrona pelo update()
  _asyncWifiConnecting     = false;
  _asyncWifiRetryWaitUntil = 0;

  if (!forceReconnect && checkWiFi() && checkIP()) {
    applyWifiPowerProfile(_powerBoostActive);
    setState(isMqttReallyConnected() ? LW_MQTT_READY : LW_NET_READY);
    return true;
  }

  if (forceReconnect) {
    _expectingWifiDrop = true;
    WiFi.disconnect(false, false);
    safeDelay(200);
    _expectingWifiDrop = false;
  }

  uint32_t timeout = (netTimeoutMs > 0) ? netTimeoutMs : _cfg.wifiConnectTimeoutMs;
  uint8_t  maxRetries = max((uint8_t)1, _cfg.wifiHandshakeRetries);
  uint8_t  retryCount = 0;

  logf("[LiteWIFI] Conectando ao Wi-Fi '%s' (timeout=%lus)...\n", _cfg.ssid, timeout / 1000UL);

  // desativa modem-sleep durante associacao e DHCP
  // conexao ocorre mais rapido
  applyWifiPowerProfile(true);

  _wifiConnecting        = true;
  _wifiDropDuringConnect = false;
  _connectDropReason     = 0;

  bool localBoost = false;
  if (_cfg.boostPowerOnTx && !_powerBoostActive && _cfg.powerMode != LW_POWER_PERFORMANCE) {
    setPowerBoost(true);
    localBoost = true;
  }

  startWifiAssociation();

  //WiFi.begin(_cfg.ssid, _cfg.password);

  uint32_t start = millis();

  while ((uint32_t)(millis() - start) < timeout)
  {
    if (checkWiFi() && checkIP())
    {
      _wifiConnecting = false;
      _failCount               = 0;
      g_wifiRtcState.failCount = 0;
      _recoveryBackoffMs       = 5000UL;

      // restaura perfil de economia apos obtencao ip
      applyWifiPowerProfile(_powerBoostActive);

      int rssi = getSignalQuality();
      _diag.rssi = rssi;
      logf("[LiteWIFI] Wi-Fi conectado | IP=%s | RSSI=%d dBm\n",_diag.localIP, rssi);

      setState(LW_NET_READY);
      if(_cfg.enableNtp && !_ntpConfigured) syncTime(0);

      if (localBoost) setPowerBoost(false);

      return true;
    }
    // Se o AP derrubou o handshake:
    if (_wifiDropDuringConnect)
    {
      uint8_t reason = _connectDropReason;
      _wifiDropDuringConnect = false;

      if (retryCount < maxRetries && isTransientWifiReason(reason))
      {
        retryCount++;
        uint32_t elapsed = (uint32_t)(millis() - start);
        
        if (elapsed + 1200UL < timeout)
        {
          logf("[LiteWIFI] Retentando associacao Wi-Fi (%u/%u) apos reason=%u (%s)...\n",retryCount, maxRetries, reason, decodeWifiReason(reason));

          // pausa para o AP descartar a sessao anterior antes da nova tentativa
          safeDelay(800UL * retryCount);
          _expectingWifiDrop = true;
          WiFi.disconnect(false, false);
          safeDelay(300);
          _expectingWifiDrop = false;

          //WiFi.begin(_cfg.ssid, _cfg.password);
          startWifiAssociation();
          continue;
        }
      }
    }
    safeDelay(100);
  }
  _wifiConnecting    = false;
  _lastRecoveryTryMs = millis(); // Garante respeito ao backoff inicial no update()
  applyWifiPowerProfile(_powerBoostActive);

  logf("[LiteWIFI] ERRO: Timeout na conexao Wi-Fi (ultimo reason=%u: %s).\n", _diag.lastWifiReason, decodeWifiReason(_diag.lastWifiReason));
  _diag.lastStatus = LW_ERR_WIFI_NOT_CONNECTED;
  
  setState(LW_NET_DISCONNECTED);
  if (localBoost) setPowerBoost(false);
  
  return false;
}

bool LiteWIFI::disconnectNetwork()
{
  _asyncWifiConnecting     = false;
  _wifiConnecting          = false;
  _asyncWifiRetryWaitUntil = 0;

  mqttDisconnect(false);
  tcpDisconnect();

  _expectingWifiDrop = true;
  WiFi.disconnect(false, false);
  safeDelay(150);
  _expectingWifiDrop = false;
  _wasWifiConnected  = false;

  _diag.wifiConnected = false;
  setDiagIp("0.0.0.0");
  setState(LW_NET_DISCONNECTED);
  return true;
}

bool LiteWIFI::sleep(bool disableRadio)
{
  if (_isSleeping) return true;

  logf("[LiteWIFI] Entrando em modo Sleep (disableRadio=%d)...\n", disableRadio);

  _isSleeping = true;
  _expectingWifiDrop = true;
  _asyncWifiConnecting     = false;
  _wifiConnecting          = false;
  _asyncWifiRetryWaitUntil = 0;

  // desconexoes seguras antes do deep sleep
  mqttDisconnect(true);
  tcpDisconnect();
  WiFi.disconnect(true, false);

  if (disableRadio) {
    WiFi.mode(WIFI_OFF);
    //esp_wifi_stop();        // stop nativo
  }
  _wasWifiConnected  = false;
  _expectingWifiDrop = false;
  setDiagIp("0.0.0.0");
  setState(LW_SLEEPING);

  return true;
}

bool LiteWIFI::wake(){
  if (!_isSleeping) return true;
  logf("[LiteWIFI] Acordando radio Wi-Fi...\n");
  _isSleeping = false;
  return begin();
}

bool LiteWIFI::prepareForEspDeepSleep() {
  logf("[LiteWIFI] Preparando ESP32 para Deep Sleep (salvando msgSeq=%u em RTC)...\n", _msgSeq);
  g_wifiRtcState.magic     = LITEWIFI_RTC_MAGIC;
  g_wifiRtcState.msgSeq    = _msgSeq;
  g_wifiRtcState.failCount = _failCount;
  return sleep(true);
}

bool LiteWIFI::isWakingFromDeepSleep() {
  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  return (cause != ESP_SLEEP_WAKEUP_UNDEFINED && g_wifiRtcState.magic == LITEWIFI_RTC_MAGIC);
}

uint32_t LiteWIFI::getRtcBootCount() const {
  return g_wifiRtcState.bootCount;
}

void LiteWIFI::update()
{
  // nao realiza acoes caso esteja em sleep do radio ou nao init
  if (_isSleeping) return;
  if (_state == LW_UNINITIALIZED && !_cfg.autoRecoverInUpdate) return;

  uint32_t now = millis();

  // acompanha reconexao wifi assincrona (nao bloqueia loop e recepcoes de outras tecnologias)
  if (_asyncWifiConnecting)
  {
    if (checkWiFi() && checkIP()) {
      _asyncWifiConnecting     = false;
      _wifiConnecting          = false;
      _asyncWifiRetryWaitUntil = 0;
      _failCount               = 0;
      g_wifiRtcState.failCount = 0;
      _recoveryBackoffMs       = 5000UL;

      applyWifiPowerProfile(_powerBoostActive);

      int rssi = getSignalQuality();
      _diag.rssi = rssi;
      logf("[LiteWIFI] [UPDATE] Wi-Fi recuperado (async) | IP=%s | RSSI=%d dBm\n",
           _diag.localIP, rssi);
      setState(isMqttReallyConnected() ? LW_MQTT_READY : LW_NET_READY);

      // modo persistente: libera proximo ciclo para conectar MQTT sem esperar backoff
      if (_cfg.mqttMode == LW_MQTT_PERSISTENT) _lastRecoveryTryMs = now - _recoveryBackoffMs;

      // config rtc
      if(_cfg.enableNtp && !_ntpConfigured && isNetReady()) syncTime(0);
      return;
    }

    // Trata falha transitoria de handshake (ex: reason=2) sem travar o loop
    if (_wifiDropDuringConnect) {
      uint8_t reason = _connectDropReason;
      _wifiDropDuringConnect = false;
      uint8_t maxRetries = max((uint8_t)1, _cfg.wifiHandshakeRetries);

      if (_asyncWifiRetries < maxRetries && isTransientWifiReason(reason)) {
        _asyncWifiRetries++;
        _asyncWifiRetryWaitUntil = now + 600UL;
        logf("[LiteWIFI] [UPDATE] Retentativa Wi-Fi (%u/%u) agendada apos reason=%u (%s)...\n", _asyncWifiRetries, maxRetries, reason, decodeWifiReason(reason));
      }
    }

    if (_asyncWifiRetryWaitUntil != 0 && (int32_t)(now - _asyncWifiRetryWaitUntil) >= 0) {
      _asyncWifiRetryWaitUntil = 0;
      _expectingWifiDrop = true;
      WiFi.disconnect(false, false);
      _expectingWifiDrop = false;
      startWifiAssociation();
    }

    // timeout da tentativa assincrona
    if ((uint32_t)(now - _asyncWifiStartMs) >= _cfg.wifiConnectTimeoutMs) {
      _asyncWifiConnecting     = false;
      _wifiConnecting          = false;
      _asyncWifiRetryWaitUntil = 0;
      _failCount++;
      g_wifiRtcState.failCount = _failCount;
      _recoveryBackoffMs       = min(_recoveryBackoffMs * 2UL, 60000UL);
      _lastRecoveryTryMs       = now;
      _diag.lastStatus         = LW_ERR_WIFI_NOT_CONNECTED;
      applyWifiPowerProfile(_powerBoostActive);
      logf("[LiteWIFI] [UPDATE] Timeout na recuperacao Wi-Fi (proxima tentativa em %lus).\n",
           _recoveryBackoffMs / 1000UL);
      setState(LW_RECOVERING);
    }
    return;
  }

  // desconexao automatica por ociosidade no modo ON_DEMAND
  if (_cfg.mqttMode == LW_MQTT_ON_DEMAND && _cfg.mqttIdleTimeoutMs > 0 && _state == LW_MQTT_READY && (uint32_t)(now - _lastMqttActivityMs) >= _cfg.mqttIdleTimeoutMs) {
    logf("[LiteWIFI] [UPDATE] MQTT ocioso por %lus -> fechando sessao (economia de energia).\n", _cfg.mqttIdleTimeoutMs / 1000UL);
    mqttDisconnect(_cfg.destroyMqttOnIdle);
  }

  // recuperacao automatica controlada por backoff exponencial
  bool needMqtt = (_cfg.mqttMode == LW_MQTT_PERSISTENT);
  bool needsRecovery = (_state == LW_UNINITIALIZED || _state == LW_NET_DISCONNECTED || _state == LW_RECOVERING || (needMqtt && _state == LW_NET_READY));

  // recuperacao automatica controlada por backoff exponencial
  if (_cfg.autoRecoverInUpdate && needsRecovery)
  {
    if ((uint32_t)(now - _lastRecoveryTryMs) >= _recoveryBackoffMs)
    {
      _lastRecoveryTryMs = now;
      logf("[LiteWIFI] [UPDATE] Recuperacao controlada (estado=%s, modo=%s, espera=%lus)\n", stateToString(_state), mqttModeToString(_cfg.mqttMode), _recoveryBackoffMs / 1000UL);

      if (_state == LW_UNINITIALIZED) {
        if (!begin()) {
          _recoveryBackoffMs = min(_recoveryBackoffMs * 2UL, 60000UL);
          return;
        }
      }

      // Se Wi-Fi + IP ja estão OK
      if (checkWiFi() && checkIP())
      {
        if (!needMqtt) {
          _failCount               = 0;
          g_wifiRtcState.failCount = 0;
          _recoveryBackoffMs       = 5000UL;
          setState(LW_NET_READY);
          return;
        }

        // modo persistente: reconecta MQTT
        if (mqttConnect()) {
          _recoveryBackoffMs = 5000UL;
        } else {
          _recoveryBackoffMs = min(_recoveryBackoffMs * 2UL, 60000UL);
          _lastRecoveryTryMs = millis();
          setState(LW_RECOVERING);
        }
        return;
      }

      // wifi caiu: se falhou varias vezes seguidas, recicla radio antes de iniciar associacao
      if (_failCount >= 4) {
        logf("[LiteWIFI] [UPDATE] Reciclando radio Wi-Fi apos %u falhas...\n", _failCount);
        mqttDisconnect(true);
        tcpDisconnect();
        _expectingWifiDrop = true;
        WiFi.disconnect(true, (_failCount >= 6));
        WiFi.mode(WIFI_OFF);
        safeDelay(250);
        _expectingWifiDrop = false;
        if (_failCount >= 6) {
          _failCount = 0;
          g_wifiRtcState.failCount = 0;
        }
        begin();
      }
      // inicia reconexao wifi  assincrona
      applyWifiPowerProfile(true);
      _wifiConnecting          = true;
      _wifiDropDuringConnect   = false;
      _connectDropReason       = 0;
      _asyncWifiConnecting     = true;
      _asyncWifiStartMs        = millis();
      _asyncWifiRetries        = 0;
      _asyncWifiRetryWaitUntil = 0;
      startWifiAssociation();
    }
    return;
  }
  // health check 
  if ((uint32_t)(now - _lastHealthCheckMs) >= _cfg.healthCheckIntervalMs)
  {
    _lastHealthCheckMs = now;
    _diag.freeHeap     = ESP.getFreeHeap();
    _diag.minFreeHeap  = ESP.getMinFreeHeap();

    if (!checkWiFi() || !checkIP()) {
      setState(LW_NET_DISCONNECTED);
      return;
    }
    checkSignal();
    if (_state == LW_MQTT_READY && !isMqttReallyConnected())  setState(LW_NET_READY);
  }
}

bool LiteWIFI::initMqttClient(const char* willTopic, const char* willMsg, uint8_t willQos, bool willRetain)
{
  // evitar bugs internos
  if (_mqttClient != nullptr)   return true;

  _resolvedUri = buildBrokerUri();
  _lwtTopic    = (willTopic && strlen(willTopic) > 0) ? String(willTopic) : String("");
  _lwtMsg      = (willMsg   && strlen(willMsg)   > 0) ? String(willMsg)   : String("");

  // Garante buffer suficiente para quadros fragmentados e escapados
  uint16_t minBuf = (uint16_t)min((size_t)16384, _cfg.maxChunkSize * 2 + 256);
  uint16_t bufSz  = max(_cfg.mqttBufferSize, minBuf);
  _activeMqttBufSz = bufSz;

  esp_mqtt_client_config_t mqttCfg = {};

  // avalia versao core
    #if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
    // ESP-IDF v5.x (Arduino-ESP32 v3.x)
    mqttCfg.broker.address.uri                  = _resolvedUri.c_str();
    mqttCfg.credentials.client_id               = _resolvedClientId.c_str();
    mqttCfg.session.keepalive                   = _cfg.keepAliveS;
    mqttCfg.session.disable_clean_session       = !_cfg.cleanSession;
    mqttCfg.session.protocol_ver                = MQTT_PROTOCOL_V_3_1_1;
    mqttCfg.network.disable_auto_reconnect      = true;
    mqttCfg.network.timeout_ms                  = (int)_cfg.networkTimeoutMs;
    mqttCfg.buffer.size                         = bufSz;
    mqttCfg.buffer.out_size                     = bufSz;
    mqttCfg.task.priority                       = _cfg.mqttTaskPrio;
    mqttCfg.task.stack_size                     = _cfg.mqttTaskStack;

    if (_cfg.mqttUser && strlen(_cfg.mqttUser) > 0) {
        mqttCfg.credentials.username = _cfg.mqttUser;
        if (_cfg.mqttPass && strlen(_cfg.mqttPass) > 0)     mqttCfg.credentials.authentication.password = _cfg.mqttPass;
    }
    if (_cfg.useTls) {
        mqttCfg.broker.verification.certificate = _cfg.caCertPem;
        mqttCfg.broker.verification.skip_cert_common_name_check = _cfg.skipCertCommonNameCheck;
        if (_cfg.clientCertPem && _cfg.clientKeyPem) {
            mqttCfg.credentials.authentication.certificate = _cfg.clientCertPem;
            mqttCfg.credentials.authentication.key         = _cfg.clientKeyPem;
        }
    }
    if (!_lwtTopic.isEmpty()) {
        mqttCfg.session.last_will.topic   = _lwtTopic.c_str();
        mqttCfg.session.last_will.msg     = _lwtMsg.c_str();
        mqttCfg.session.last_will.msg_len = _lwtMsg.length();
        mqttCfg.session.last_will.qos     = willQos;
        mqttCfg.session.last_will.retain  = willRetain ? 1 : 0;
    }
    #else
    // Configuracao ESP-IDF v4.x (Arduino-ESP32 v2.x)
    mqttCfg.uri                         = _resolvedUri.c_str();
    mqttCfg.client_id                   = _resolvedClientId.c_str();
    mqttCfg.keepalive                   = _cfg.keepAliveS;
    mqttCfg.disable_clean_session       = _cfg.cleanSession ? 0 : 1;
    mqttCfg.protocol_ver                = MQTT_PROTOCOL_V_3_1_1;
    mqttCfg.disable_auto_reconnect      = true;
    mqttCfg.network_timeout_ms          = (int)_cfg.networkTimeoutMs;
    mqttCfg.buffer_size                 = bufSz;
    mqttCfg.out_buffer_size             = bufSz;
    mqttCfg.task_prio                   = _cfg.mqttTaskPrio;
    mqttCfg.task_stack                  = _cfg.mqttTaskStack;

    if (_cfg.mqttUser && strlen(_cfg.mqttUser) > 0) {
        mqttCfg.username = _cfg.mqttUser;
        if (_cfg.mqttPass && strlen(_cfg.mqttPass) > 0) {
        mqttCfg.password = _cfg.mqttPass;
        }
    }

    if (_cfg.useTls) {
        mqttCfg.cert_pem                    = _cfg.caCertPem;
        mqttCfg.skip_cert_common_name_check = _cfg.skipCertCommonNameCheck;
        if (_cfg.clientCertPem && _cfg.clientKeyPem) {
        mqttCfg.client_cert_pem = _cfg.clientCertPem;
        mqttCfg.client_key_pem  = _cfg.clientKeyPem;
        }
    }

    if (!_lwtTopic.isEmpty()) {
        mqttCfg.lwt_topic   = _lwtTopic.c_str();
        mqttCfg.lwt_msg     = _lwtMsg.c_str();
        mqttCfg.lwt_msg_len = _lwtMsg.length();
        mqttCfg.lwt_qos     = willQos;
        mqttCfg.lwt_retain  = willRetain ? 1 : 0;
    }
    #endif

  // checa se conseguiu realizar conexao mqtt com broker
  _mqttClient = esp_mqtt_client_init(&mqttCfg);
  if (!_mqttClient) {
    logf("[LiteWIFI] ERRO: Falha em esp_mqtt_client_init().\n");
    _diag.lastStatus = LW_ERR_MQTT_NOT_STARTED;
    return false;
  }
  esp_err_t err = esp_mqtt_client_register_event(_mqttClient, MQTT_EVENT_ANY, &LiteWIFI::mqttEventBridge, this);
  if (err != ESP_OK) {
    logf("[LiteWIFI] ERRO: Falha ao registrar eventos ESP-MQTT (err=%d).\n", err);
    destroyMqttClient();
    return false;
  }

  return true;
}

void LiteWIFI::destroyMqttClient()
{
    // obs: nao chamar dentro de callback mqtt
  if (_mqttClient) {
    if (_diag.mqttStarted) {
      esp_mqtt_client_stop(_mqttClient);
    }
    esp_mqtt_client_destroy(_mqttClient);
    _mqttClient = nullptr;
  }
  portENTER_CRITICAL(&_spinlock);
  _mqttConnFlag = false;
  strncpy(_lastMqttIp, "0.0.0.0", sizeof(_lastMqttIp));
  portEXIT_CRITICAL(&_spinlock);

  _diag.mqttStarted   = false;
  _diag.mqttConnected = false;
}

bool LiteWIFI::mqttConnect(const char* willTopic, const char* willMsg, uint8_t willQos, bool willRetain)
{
   if (_isSleeping) {
    logf("[LiteWIFI] MQTT Connect bloqueado: em sleep.\n");
    _diag.lastStatus = LW_ERR_SLEEPING;
    return false;
  }
  if (!checkWiFi() || !checkIP()) {
    setState(LW_NET_DISCONNECTED);
    return false;
  }
  if (isMqttReallyConnected()) {
    setState(LW_MQTT_READY);
    return true;
  }

  // boost temporario para handshake tcp/mqtt (sem latencia max_modem))
  bool localBoost = false;
  if (_cfg.boostPowerOnTx && !_powerBoostActive && _cfg.powerMode != LW_POWER_PERFORMANCE) {
    setPowerBoost(true);
    localBoost = true;
  }

  // Detecta mudanca de IP local desde a ultima sessao MQTT
  bool ipChanged = false;
  if (_diag.mqttStarted && strcmp(_lastMqttIp, "0.0.0.0") != 0) {
    ipChanged = (strcmp(_lastMqttIp, _diag.localIP) != 0);
  }

  // Recria cliente se nao existir
  if (_mqttClient == nullptr || ipChanged || (willTopic && strlen(willTopic) > 0))
  {
    if (ipChanged) {
      logf("[LiteWIFI] IP alterado (%s -> %s). Recriando cliente ESP-MQTT.\n", _lastMqttIp, _diag.localIP);
    }
    _expectingMqttDrop = true;
    destroyMqttClient();
    _expectingMqttDrop = false;

    if (!initMqttClient(willTopic, willMsg, willQos, willRetain)) {
      _failCount++;
      _lastRecoveryTryMs = millis();
      return false;
    }
  }

  xEventGroupClearBits(_mqttEvents, EVT_MQTT_CONNECTED | EVT_MQTT_DISCONNECTED | EVT_MQTT_ERROR);
  esp_err_t err;

  if (!_diag.mqttStarted)
  {
    err = esp_mqtt_client_start(_mqttClient);
    if (err == ESP_OK)  _diag.mqttStarted = true;
  } else
  {
    err = esp_mqtt_client_reconnect(_mqttClient);

    // Fallback: se reconnect falhar por estado interno inconsistente, recria limpo
    if (err != ESP_OK)
    {
      logf("[LiteWIFI] Reconnect retornou err=%d. Recriando cliente ESP-MQTT.\n", err);

      _expectingMqttDrop = true;
      destroyMqttClient();
      _expectingMqttDrop = false;

      if (initMqttClient(willTopic, willMsg, willQos, willRetain)) {
        err = esp_mqtt_client_start(_mqttClient);
        if (err == ESP_OK) _diag.mqttStarted = true;
      }
    }

  }
  if (err != ESP_OK) {
    logf("[LiteWIFI] ERRO ao iniciar/reconectar ESP-MQTT (err=%d).\n", err);
    _diag.lastStatus   = LW_ERR_MQTT_NOT_STARTED;
    _failCount++;
    _lastRecoveryTryMs = millis();
    return false;
  }
  // Aguarda MQTT_EVENT_CONNECTED em fatias de 50ms alimentando WDT
  uint32_t timeoutMs = _cfg.networkTimeoutMs + 5000UL;
  uint32_t start = millis();

  while ((uint32_t)(millis() - start) < timeoutMs)
  {
    if (_wdtCb) _wdtCb();

    EventBits_t bits = xEventGroupWaitBits(
      _mqttEvents,
      EVT_MQTT_CONNECTED | EVT_MQTT_ERROR | EVT_MQTT_DISCONNECTED,
      pdFALSE, pdFALSE, pdMS_TO_TICKS(50)
    );

    if (bits & EVT_MQTT_CONNECTED) {
      _diag.lastStatus = LW_OK;
      _lastMqttActivityMs = millis();
      if (localBoost) setPowerBoost(false);
      return true;
    }
    if (bits & (EVT_MQTT_ERROR | EVT_MQTT_DISCONNECTED)) {
      break;
    }
  }

  logf("[LiteWIFI] ERRO: Falha ou timeout aguardando CONNACK do broker.\n");
  _diag.lastStatus   = LW_ERR_MQTT_NOT_CONNECTED;
  _failCount++;
  _lastRecoveryTryMs = millis();

  if (localBoost) setPowerBoost(false);

  if (checkWiFi() && checkIP()) {
    setState(LW_NET_READY);
  } else {
    setState(LW_NET_DISCONNECTED);
  }
  return false;
}

bool LiteWIFI::mqttDisconnect(bool destroyClient)
{
  // desconexao segura

  _expectingMqttDrop = true;

  if (_mqttClient)
  {
    if (isMqttReallyConnected()) {
      esp_mqtt_client_disconnect(_mqttClient);
      safeDelay(150);
    }
    if (destroyClient) {
      destroyMqttClient();
    }
  }
  portENTER_CRITICAL(&_spinlock);
  _mqttConnFlag = false;
  portEXIT_CRITICAL(&_spinlock);
  _diag.mqttConnected = false;

  if (!_isSleeping && _state == LW_MQTT_READY) {
    setState(checkWiFi() ? LW_NET_READY : LW_NET_DISCONNECTED);
  }
  _expectingMqttDrop = false;

  return true;
}

bool LiteWIFI::isMqttReallyConnected()
{
    // verificacao mqtt sem falso pos

  if (_isSleeping || !_mqttClient || !_diag.mqttStarted) {
    _diag.mqttConnected = false;
    return false;
  }

  bool conn = false;
  portENTER_CRITICAL(&_spinlock);
  conn = _mqttConnFlag;
  portEXIT_CRITICAL(&_spinlock);

  bool reallyOk = conn && checkWiFi() && checkIP();
  _diag.mqttConnected = reallyOk;
  return reallyOk;
}


bool LiteWIFI::publishQoS1(const char* topic, const String& payload, bool retain, bool skipPreFlight) {
  return publishQoS1(topic, payload.c_str(), payload.length(), retain, skipPreFlight);
}

bool LiteWIFI::publishQoS1(const char* topic, const char* payload, size_t len, bool retain, bool skipPreFlight)
{
  // verificacoes antes de publicacao para evitar bugs
  if (_isSleeping) {
    logf("[LiteWIFI] [PUB] Bloqueado: sistema em sleep.\n");
    _diag.lastStatus = LW_ERR_SLEEPING;
    return false;
  }

  if (!topic || strlen(topic) == 0 || !payload) {
    _diag.lastStatus = LW_ERR_MQTT_PUB_FAILED;
    return false;
  }

  // Valida se cabecalho MQTT + topico + payload
  size_t estimatedFrameLen = strlen(topic) + len + 16;
  if (_activeMqttBufSz > 0 && estimatedFrameLen > _activeMqttBufSz) {
    logf("[LiteWIFI] [PUB] Payload (%u B) excede buffer MQTT (%u B).\n",(unsigned)estimatedFrameLen, (unsigned)_activeMqttBufSz);
    _diag.lastStatus = LW_ERR_PAYLOAD_TOO_LARGE;
    return false;
  }

  if (!skipPreFlight) {
    if (preFlightCheck(true, false) != LW_OK)   return false;
  } else if (!isMqttReallyConnected()) {
    _diag.lastStatus = LW_ERR_MQTT_NOT_CONNECTED;
    return false;
  }

  // verifica congestionamento via esp-idf
  // OBS: outbox
  int outbox = esp_mqtt_client_get_outbox_size(_mqttClient);
  _diag.outboxSize = outbox;

  if (outbox > (int)_cfg.maxOutboxBytes) {
    logf("[LiteWIFI] [PUB] Outbox congestionada (%d B > %u B).\n", outbox, (unsigned)_cfg.maxOutboxBytes);
    _diag.lastStatus = LW_ERR_MQTT_OUTBOX_CONGESTED;
    _failCount++;
    return false;
  }

  bool localBoost = false;
  if (_cfg.boostPowerOnTx && !_powerBoostActive && _cfg.powerMode != LW_POWER_PERFORMANCE) {
    setPowerBoost(true);
    localBoost = true;
  }

  // Limpa ring buffer de PUBACK antes da chamada (evita race condition Core 0 / Core 1)
  clearPubAckRing();
  xEventGroupClearBits(_mqttEvents, EVT_MQTT_PUBACK | EVT_MQTT_ERROR | EVT_MQTT_DISCONNECTED);

  uint8_t timeoutS = constrain(_cfg.pubTimeoutS, 1, 180);
  logf("[LiteWIFI] [PUB] Enviando %u B em QoS 1 para '%s' (timeout=%us)...\n", (unsigned)len, topic, timeoutS);

  // QoS fixo em 1 conforme requisito de projeto
  int msgId = esp_mqtt_client_publish(_mqttClient, topic, payload, (int)len, 1, retain ? 1 : 0);
  _diag.lastPubMsgId = msgId;

  if (msgId <= 0)
  {
    if (msgId == -2) {
      logf("[LiteWIFI] [PUB] Outbox cheia no ESP-MQTT (ret=-2).\n");
      _diag.lastStatus = LW_ERR_MQTT_OUTBOX_CONGESTED;
    } else {
      logf("[LiteWIFI] [PUB] Falha ao enviar QoS 1 (ret=%d).\n", msgId);
      _diag.lastStatus = LW_ERR_MQTT_PUB_FAILED;
    }
    _failCount++;
    if (localBoost) setPowerBoost(false);
    return false;
  }
  // Aguarda PUBACK correspondente ao msgId exato
  uint32_t timeoutMs = (uint32_t)timeoutS * 1000UL;
  uint32_t start = millis();

  while ((uint32_t)(millis() - start) < timeoutMs)
  {
    if (_wdtCb) _wdtCb();

    // Checa ring buffer antes do wait (caso PUBACK tenha chegado antes do retorno de publish)
    if (consumePubAck(msgId)) {
      _diag.lastStatus = LW_OK;
      _failCount = 0;
      _lastMqttActivityMs = millis();
      if (localBoost) setPowerBoost(false);
      return true;
    }

    EventBits_t bits = xEventGroupWaitBits(
      _mqttEvents,
      EVT_MQTT_PUBACK | EVT_MQTT_DISCONNECTED | EVT_MQTT_ERROR,
      pdFALSE, pdFALSE, pdMS_TO_TICKS(50)
    );

    if (bits & EVT_MQTT_PUBACK) {
      xEventGroupClearBits(_mqttEvents, EVT_MQTT_PUBACK);
      if (consumePubAck(msgId)) {
        _diag.lastStatus = LW_OK;
        _failCount = 0;
        _lastMqttActivityMs = millis();
        if (localBoost) setPowerBoost(false);
        return true;
      }
    }
    if (bits & EVT_MQTT_DISCONNECTED) {
      logf("[LiteWIFI] [PUB] Conexao caiu aguardando PUBACK (msg_id=%d).\n", msgId);
      _diag.lastStatus = LW_ERR_MQTT_NOT_CONNECTED;
      _failCount++;
      if (localBoost) setPowerBoost(false);
      return false;
    }
  }
  logf("[LiteWIFI] [PUB] Timeout aguardando PUBACK (msg_id=%d).\n", msgId);
  _diag.lastStatus = LW_ERR_MQTT_PUBACK_TIMEOUT;
  _failCount++;
  if (localBoost) setPowerBoost(false);
  return false;
}

bool LiteWIFI::publishSmart(const char* topic, const String& payload, size_t maxChunkOverride)
{
  // publicacao qos 1 dividida em diversos fragmentos
  // remontagem inteligente no node-red

  if (_isSleeping) {
    logf("[LiteWIFI] MQTT Publish bloqueado: em sleep.\n");
    return false;
  }

  size_t limit = (maxChunkOverride > 0) ? maxChunkOverride : _cfg.maxChunkSize;
  if (limit < 128)  limit = 128;
  if (limit > 9500) limit = 9500;

  // Payload dentro do limite: envia diretamente em QoS 1
  if (payload.length() <= limit) {
    return publishQoS1(topic, payload, false, false);
  }

  // OBS: FRAGMENTACAO IDENTICA AO LITEGSM: utilizar o mesmo function do LiteGSM

  const size_t dataPerChunk = (limit > 64) ? (limit - 64) : limit;
  const size_t totalLen     = payload.length();
  const size_t totalParts   = (totalLen + dataPerChunk - 1) / dataPerChunk;

  char msgId[12];
  snprintf(msgId, sizeof(msgId), "%04X", ++_msgSeq);
  g_wifiRtcState.msgSeq = _msgSeq;

  logf("[LiteWIFI] [SMART] Payload (%u B) > %u B. Fragmentando em %u partes (id=%s)\n", (unsigned)totalLen, (unsigned)limit, (unsigned)totalParts, msgId);

  for (size_t idx = 0; idx < totalParts; idx++)
  {
    size_t offset   = idx * dataPerChunk;
    size_t chunkLen = min(dataPerChunk, totalLen - offset);

    String slice = payload.substring(offset, offset + chunkLen);
    slice.replace("\\", "\\\\");
    slice.replace("\"", "\\\"");
    slice.replace("\r", "\\r");
    slice.replace("\n", "\\n");
    slice.replace("\t", "\\t");

    String frame;
    frame.reserve(slice.length() + 64);
    frame += "{\"m\":\"";
    frame += msgId;
    frame += "\",\"i\":";
    frame += String(idx + 1);
    frame += ",\"n\":";
    frame += String(totalParts);
    frame += ",\"d\":\"";
    frame += slice;
    frame += "\"}";

    if (!publishQoS1(topic, frame, false, (idx > 0))) {
      logf("[LiteWIFI] [SMART] Falha na parte %u/%u. Abortando quadro %s.\n",(unsigned)(idx + 1), (unsigned)totalParts, msgId);
      return false;
    }
    // obs: roda o pre flight apenas para parte 1
    if (idx + 1 < totalParts) {
      safeDelay(80);
    }
  }

  return true;
}

bool LiteWIFI::publishOnDemand(const char* topic, const String& payload, bool keepSessionOpen, size_t maxChunkOverride)
{
  if (_isSleeping) {
    logf("[LiteWIFI] [ON-DEMAND] Bloqueado: sistema em sleep.\n");
    _diag.lastStatus = LW_ERR_SLEEPING;
    return false;
  }
  // ativa boost RF unico para todo o ciclo (connect + publish + PUBACK)
  bool localBoost = false;
  if (_cfg.boostPowerOnTx && !_powerBoostActive && _cfg.powerMode != LW_POWER_PERFORMANCE) {
    setPowerBoost(true);
    localBoost = true;
  }
  // garante Wi-Fi conectado
  if (!checkWiFi() || !checkIP()) {
    if (!connectNetwork()) {
      if (localBoost) setPowerBoost(false);
      return false;
    }
  }
  // abre sessao MQTT se ainda nao estiver aberta
  if (!isMqttReallyConnected()) {
    if (!mqttConnect()) {
      if (localBoost) setPowerBoost(false);
      return false;
    }
  }
  // publica em QoS 1 com confirmacao de PUBACK+frag automatica
  bool ok = publishSmart(topic, payload, maxChunkOverride);
  _lastMqttActivityMs = millis();

  // encerra sessao MQTT (e libera task/RAM)
  bool shouldStayOpen = keepSessionOpen || (_cfg.mqttIdleTimeoutMs > 0);
  if (!shouldStayOpen)  mqttDisconnect(_cfg.destroyMqttOnIdle);

  // retorna imediatamente para o perfil de economia (modem-sleep)
  if (localBoost) setPowerBoost(false);

  return ok;
}

bool LiteWIFI::configureSafeTcpSocket(int sock, uint32_t timeoutMs)
{
   int flag = 1;

  // Desativa para envio imediato sem retencao em buffer
  setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));

  // keepalive tcp para deteccao de queda silenciosa do peer (sessao)
  setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &flag, sizeof(flag));
  int keepIdle  = 15;
  int keepIntvl = 5;
  int keepCnt   = 3;
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE,  &keepIdle,  sizeof(keepIdle));
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &keepIntvl, sizeof(keepIntvl));
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT,   &keepCnt,   sizeof(keepCnt));

  struct timeval tv;
  tv.tv_sec  = timeoutMs / 1000UL;
  tv.tv_usec = (timeoutMs % 1000UL) * 1000UL;
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  return true;
}

bool LiteWIFI::tcpConnect(const char* host, uint16_t port, uint32_t timeoutMs)
{
    // conexao tcp

  // obs: checa condicoes de IP atribuidos pela rede
  // geralmente dhcp
  if (!checkWiFi() || !checkIP()) {
    _diag.lastStatus = LW_ERR_WIFI_NOT_CONNECTED;
    return false;
  }

  // evitar bugs caso o tcp ja esteja conectado
  tcpDisconnect();
  if (_wdtCb) _wdtCb();

  struct addrinfo hints = {};
  hints.ai_family   = AF_INET;
  hints.ai_socktype = SOCK_STREAM;

  char portStr[8];
  snprintf(portStr, sizeof(portStr), "%u", port);

  struct addrinfo* res = nullptr;
  int dnsErr = getaddrinfo(host, portStr, &hints, &res);
  if (_wdtCb) _wdtCb();

  if (dnsErr != 0 || !res) {
    logf("[LiteWIFI] [TCP] Erro DNS para %s (err=%d).\n", host, dnsErr);
    _diag.lastStatus = LW_ERR_TCP_CONNECT_FAILED;
    return false;
  }

  int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (sock < 0) {
    freeaddrinfo(res);
    _diag.lastStatus = LW_ERR_TCP_CONNECT_FAILED;
    return false;
  }

  // Conexao nao bloqueante controlada por select() com alimentacao de WDT
  int flags = fcntl(sock, F_GETFL, 0);
  fcntl(sock, F_SETFL, flags | O_NONBLOCK);

  int rc = connect(sock, res->ai_addr, res->ai_addrlen);
  freeaddrinfo(res);

  if (rc < 0 && errno != EINPROGRESS) {
    close(sock);
    _diag.lastStatus = LW_ERR_TCP_CONNECT_FAILED;
    return false;
  }

  if (rc != 0)
  {
    uint32_t start = millis();
    bool connected = false;
    while ((uint32_t)(millis() - start) < timeoutMs)
    {
      if (_wdtCb) _wdtCb();

      fd_set wfds;
      FD_ZERO(&wfds);
      FD_SET(sock, &wfds);
      struct timeval tv = {0, 50000}; // 50ms

      int sel = select(sock + 1, nullptr, &wfds, nullptr, &tv);
      if (sel > 0) {
        int soErr = 0;
        socklen_t len = sizeof(soErr);
        getsockopt(sock, SOL_SOCKET, SO_ERROR, &soErr, &len);
        connected = (soErr == 0);
        break;
      } else if (sel < 0) {
        break;
      }
    }
    // timeout ao firmar socket
    if (!connected) {
      logf("[LiteWIFI] [TCP] Timeout/Falha conectando em %s:%u.\n", host, port);
      close(sock);
      _diag.lastStatus = LW_ERR_TCP_CONNECT_FAILED;
      return false;
    }
  }
  // configuracao nao bloqueabte
  fcntl(sock, F_SETFL, flags & ~O_NONBLOCK);
  configureSafeTcpSocket(sock, timeoutMs);
  
  _tcpSock              = sock;
  _diag.tcpOpen         = true;
  _diag.tcpSentBytes    = 0;
  _diag.tcpAckBytes     = 0;
  _diag.tcpUnackedBytes = 0;
  _diag.lastStatus      = LW_OK;

  logf("[LiteWIFI] [TCP] Socket seguro conectado em %s:%u.\n", host, port);
  return true;
}

bool LiteWIFI::tcpDisconnect()
{
  // desconexao socket (fin etc,  ciclo tcp do handshaek)
  if (_tcpSock >= 0) {
    shutdown(_tcpSock, SHUT_RDWR);
    close(_tcpSock);
    _tcpSock = -1;
  }
  _diag.tcpOpen = false;
  return true;
}

bool LiteWIFI::checkTcpSocketOpen()
{
  if (_tcpSock < 0) {
    _diag.tcpOpen    = false;
    _diag.lastStatus = LW_ERR_TCP_NOT_CONNECTED;
    return false;
  }

  // verifica erros assincronos registrados na pilha lwIP (n é tcpip exato)
  int soErr = 0;
  socklen_t len = sizeof(soErr);
  if (getsockopt(_tcpSock, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0 || soErr != 0) {
    _diag.lastSockErrno = soErr;
    _diag.lastStatus    = LW_ERR_TCP_SOCKET_BROKEN;
    tcpDisconnect();      // Libera descritor lwIP
    return false;
  }

  // sondagem para detectar FIN/RST remoto silencioso (finalizacao socket tcp)
  uint8_t dummy;
  int r = recv(_tcpSock, &dummy, 1, MSG_PEEK | MSG_DONTWAIT);
  if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
    _diag.lastSockErrno = (r == 0) ? 0 : errno;
    _diag.lastStatus    = LW_ERR_TCP_SOCKET_BROKEN;
    tcpDisconnect();
    return false;
  }
  _diag.tcpOpen = true;
  return true;
}

bool LiteWIFI::checkTcpAckBuffer(uint32_t maxUnackedBytes)
{
    if (!checkTcpSocketOpen()) return false;

    uint32_t unacked = 0;
    #ifdef TIOCOUTQ
        int pending = 0;
        if (ioctl(_tcpSock, TIOCOUTQ, &pending) == 0 && pending >= 0)   unacked = (uint32_t)pending;
    #endif

  _diag.tcpUnackedBytes = unacked;
  if (_diag.tcpSentBytes >= unacked)    _diag.tcpAckBytes = _diag.tcpSentBytes - unacked;

  if (unacked > maxUnackedBytes) {
    _diag.lastStatus = LW_ERR_TCP_SEND_FAILED;
    return false;
  }
  return true;
}

bool LiteWIFI::sendRawTcpChecked(const uint8_t* data, size_t len, uint32_t ackTimeoutMs)
{
  if (!data || len == 0 || len > LITEWIFI_TCP_MTU) {
    _diag.lastStatus = LW_ERR_PAYLOAD_TOO_LARGE;
    return false;
  }
  if (preFlightCheck(false, true) != LW_OK)     return false;

  size_t totalSent = 0;
  uint32_t start = millis();

  while (totalSent < len && (uint32_t)(millis() - start) < ackTimeoutMs)
  {
    if (_wdtCb) _wdtCb();

    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(_tcpSock, &wfds);
    struct timeval tv = {0, 50000};

    int sel = select(_tcpSock + 1, nullptr, &wfds, nullptr, &tv);
    if (sel < 0) {
      _diag.lastSockErrno = errno;
      _diag.lastStatus    = LW_ERR_TCP_SEND_FAILED;
      tcpDisconnect();
      return false;
    }
    if (sel == 0) continue;

    int written = send(_tcpSock, data + totalSent, len - totalSent, 0);
    if (written <= 0) 
    {
      _diag.lastSockErrno = errno;
      if (errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN) {
        _diag.lastStatus = LW_ERR_TCP_SOCKET_BROKEN;
        tcpDisconnect();
      } else {
        _diag.lastStatus = LW_ERR_TCP_SEND_FAILED;
      }
      return false;
    }
    totalSent += (size_t)written;
    _diag.tcpSentBytes += (uint32_t)written;
  }
  if (totalSent != len) {
    _diag.lastStatus = LW_ERR_TCP_SEND_FAILED;
    return false;
  }
  // Valida integridade do socket apos entrega para a pilha lwIP
  if (!checkTcpAckBuffer(1024)) return false;
  
  _diag.lastStatus = LW_OK;
  return true;
}

bool LiteWIFI::checkWiFi() {
  // verifica estado wifi atuale
  bool ok = (WiFi.status() == WL_CONNECTED);
  _diag.wifiConnected = ok;
  if (!ok) _diag.lastStatus = LW_ERR_WIFI_NOT_CONNECTED;
  return ok;
}

int LiteWIFI::getSignalQuality() {
  if (WiFi.status() != WL_CONNECTED) return -127;
  return WiFi.RSSI();
}

bool LiteWIFI::checkSignal(int* outRssi)
{
    // afere qualidade do sinal 
  int rssi = getSignalQuality();
  _diag.rssi = rssi;
  if (outRssi) *outRssi = rssi;

  bool ok = (rssi != 0 && rssi > -127 && rssi >= _cfg.minRssi);
  if (!ok) {
    _diag.lastStatus = LW_ERR_WEAK_SIGNAL;
    logf("[LiteWIFI] [DIAG] Sinal Wi-Fi fraco: %d dBm (min=%d dBm)\n", rssi, _cfg.minRssi);
  }
  return ok;
}

String LiteWIFI::getLocalIP() {
    // OBS: IMPORTANTE ANTES DE PUBLICAR
  if (WiFi.status() != WL_CONNECTED) return "0.0.0.0";
  return WiFi.localIP().toString();
}

bool LiteWIFI::checkIP(String* outIp)
{
  // vefifica se foi atribuido um IP correto para tentar publicacao mqtt
  if (WiFi.status() != WL_CONNECTED) {
    setDiagIp("0.0.0.0");
    if (outIp) *outIp = "0.0.0.0";
    _diag.lastStatus = LW_ERR_INVALID_IP;
    return false;
  }

  IPAddress ip = WiFi.localIP();
  bool valid = ((uint32_t)ip != 0);

  char ipBuf[16];
  if (valid) {
    snprintf(ipBuf, sizeof(ipBuf), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
  } else {
    strncpy(ipBuf, "0.0.0.0", sizeof(ipBuf));
  }
  setDiagIp(ipBuf);
  if (outIp) *outIp = String(ipBuf);

  if (!valid) {
    _diag.lastStatus = LW_ERR_INVALID_IP;
    logf("[LiteWIFI] [DIAG] IP Invalido: '%s'\n", ipBuf);
  }
  return valid;
}

LiteWIFIStatus LiteWIFI::preFlightCheck(bool checkMqtt, bool checkRawTcp)
{
  // condicoes antes de publicar. c/ verificacao memoria ram/heap

  _diag.freeHeap    = ESP.getFreeHeap();
  _diag.minFreeHeap = ESP.getMinFreeHeap();

  if (_diag.freeHeap < 16384) {
    _diag.lastStatus = LW_ERR_MEMORY_LOW;
    logf("[LiteWIFI] [DIAG] Heap critico: %u B livres.\n", _diag.freeHeap);
    return _diag.lastStatus;
  }

  if (_isSleeping) {
    _diag.lastStatus = LW_ERR_SLEEPING;
    return _diag.lastStatus;
  }

  // ver. das condicoes da conexao de rede
  if (!checkWiFi())   return _diag.lastStatus;
  if (!checkSignal()) return _diag.lastStatus;
  if (!checkIP())     return _diag.lastStatus;

  // ver. das condicoes da conexao mqtt
  if (checkMqtt && !isMqttReallyConnected()) {
    _diag.lastStatus = LW_ERR_MQTT_NOT_CONNECTED;
    return _diag.lastStatus;
  }

  // ver. do socket tcp firmado c/ servidor broker
  if (checkRawTcp) {
    if (!checkTcpSocketOpen())    return _diag.lastStatus;
    if (!checkTcpAckBuffer(1024)) return _diag.lastStatus;
  }

  _diag.lastStatus = LW_OK;
  return LW_OK;
}

bool LiteWIFI::recoverConnection()
{
  // reconexao n bloqueante

  if (_isSleeping) return false;

  bool needMqtt = (_cfg.mqttMode == LW_MQTT_PERSISTENT);
  _failCount++;
  g_wifiRtcState.failCount = _failCount;

  // reconexao MQTT mantendo Wi-Fi ativo
  if (_failCount <= 2 && checkWiFi() && checkIP())
  {
    if (!needMqtt) {
      _failCount = 0;
      g_wifiRtcState.failCount = 0;
      setState(LW_NET_READY);
      return true;
    }
    logf("[LiteWIFI] [RECOVERY] Reconectando sessao MQTT\n");
    mqttDisconnect(false);
    safeDelay(300);
    return mqttConnect();
  }

  // recria cliente ESP-MQTT e recicla associacao wifi
  if (_failCount <= 4) {
    logf("[LiteWIFI] [RECOVERY] Recriando cliente MQTT e reciclando Wi-Fi\n");
    mqttDisconnect(true);
    disconnectNetwork();
    safeDelay(1000);
    bool netOk = connectNetwork(0, true);
    return needMqtt ? (netOk && mqttConnect()) : netOk;
  }

  // refaz ciclo wifi: caso emergencial caso quebre FSM
  if (_failCount <= 6) {
    logf("[LiteWIFI] [RECOVERY] Ciclo completo de radio wifi.\n");
    mqttDisconnect(true);
    tcpDisconnect();
    _expectingWifiDrop = true;
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_OFF);
    safeDelay(1500);
    _expectingWifiDrop = false;
    bool netOk = begin() && connectNetwork(0, true);
    return needMqtt ? (netOk && mqttConnect()) : netOk;
  }
  // recria subsistema wifi esp-idf
  logf("[LiteWIFI] [RECOVERY] Falha persistente. Reset total do wifi\n");
  _failCount = 0;
  g_wifiRtcState.failCount = 0;
  mqttDisconnect(true);
  tcpDisconnect();
  _expectingWifiDrop = true;
  WiFi.disconnect(true, true);
  WiFi.mode(WIFI_OFF);
  safeDelay(1500);
  _expectingWifiDrop = false;
  bool netOk = begin() && connectNetwork(0, true);
  return needMqtt ? (netOk && mqttConnect()) : netOk;
}

bool LiteWIFI::isTimeSynced() const {
  time_t now = 0;
  time(&now);
  return (now >= MIN_VALID_EPOCH);
}

bool LiteWIFI::syncTime(uint32_t waitMs)
{
  if (!isNetReady()) return false;

  if (isTimeSynced()) {
    _diag.timeSynced = true;
    return true;
  }

  if(waitMs == 0) {
    if (!_ntpConfigured) {
      configTzTime(_cfg.ntpTzInfo, _cfg.ntpServer1, _cfg.ntpServer2, _cfg.ntpServer3);
      _ntpConfigured = true;
      logf("[LiteWIFI] [NTP] Cliente iniciado (TZ=%s).\n", _cfg.ntpTzInfo);
    }
    _diag.timeSynced = false;
    return false;
  }

  bool localBoost = false;
  if (_cfg.boostPowerOnTx && !_powerBoostActive && _cfg.powerMode != LW_POWER_PERFORMANCE) {
    setPowerBoost(true);
    localBoost = true;
    vTaskDelay(pdMS_TO_TICKS(50)); // Garante radio acordado antes do envio UDP
  }

  // força novo disparo SNTP
  static uint8_t serverOffset = 0;
  const char* pool[3] = {
    (_cfg.ntpServer1 && _cfg.ntpServer1[0]) ? _cfg.ntpServer1 : "a.st1.ntp.br",
    (_cfg.ntpServer2 && _cfg.ntpServer2[0]) ? _cfg.ntpServer2 : "time.google.com",
    (_cfg.ntpServer3 && _cfg.ntpServer3[0]) ? _cfg.ntpServer3 : "pool.ntp.org"
  };
  const char* s1 = pool[serverOffset % 3];
  const char* s2 = pool[(serverOffset + 1) % 3];
  const char* s3 = pool[(serverOffset + 2) % 3];

  configTzTime(_cfg.ntpTzInfo, s1, s2, s3);
  _ntpConfigured = true;
  logf("[LiteWIFI] [NTP] Sincronizando via %s (TZ=%s)...\n", s1, _cfg.ntpTzInfo);

  uint32_t start = millis();
  while ((uint32_t)(millis() - start) < waitMs) {
    if (_wdtCb) _wdtCb();
    if (isTimeSynced()) break;
    vTaskDelay(pdMS_TO_TICKS(100));
  }

  if (localBoost) setPowerBoost(false);

  _diag.timeSynced = isTimeSynced();
  if (_diag.timeSynced) {
    serverOffset = 0;
    logf("[LiteWIFI] [NTP] Relogio sincronizado: %s\n", getTimestamp().c_str());
  } else {
    serverOffset = (serverOffset + 1) % 3;
    logf("[LiteWIFI] [NTP] Aguardando resposta em segundo plano.\n");
  }
  return _diag.timeSynced;
}

String LiteWIFI::getTimestamp(const char* fmtOverride)
{
  time_t now = 0;
  time(&now);
  if (now < MIN_VALID_EPOCH) {
    _diag.timeSynced = false;
    return "";
  }
  _diag.timeSynced = true;
  struct tm tmInfo;
  localtime_r(&now, &tmInfo);

  const char* fmt = (fmtOverride && fmtOverride[0] != '\0') ? fmtOverride : _cfg.timestampFormat;
  char buf[32];
  return (strftime(buf, sizeof(buf), fmt, &tmInfo) > 0) ? String(buf) : String("");
}

void LiteWIFI::printLastError(Stream* out) const
{
  Stream* s = out ? out : (_dbg ? _dbg : &Serial);

  if (!s) return;

  s->printf("[LiteWIFI] Status: %s | FSM: %s",statusToString(_diag.lastStatus), stateToString(_state));

  if (_diag.lastStatus != LW_OK) {
    if (_diag.lastWifiReason != 0 && (_diag.lastStatus == LW_ERR_WIFI_NOT_CONNECTED || _diag.lastStatus == LW_ERR_INVALID_IP)) {
      s->printf(" | WiFi: %u (%s)",_diag.lastWifiReason, decodeWifiReason(_diag.lastWifiReason));
    }
    if (_diag.lastMqttErrType != 0 || _diag.lastConnectReturnCode != 0) {
      s->printf(" | MQTT: %s (RC: %s)",decodeMqttErrorType(_diag.lastMqttErrType),decodeMqttConnectCode(_diag.lastConnectReturnCode));
    }
    if (_diag.lastTlsErr != 0) {
      s->printf(" | TLS: 0x%X", _diag.lastTlsErr);
    }
    if (_diag.lastSockErrno != 0) {
      s->printf(" | errno: %d", _diag.lastSockErrno);
    }
  }
  s->println();
}

void LiteWIFI::printDiagnostics()
{
  if (!_dbg) return;
  _dbg->flush();

  // Preserva lastStatus
  LiteWIFIStatus savedStatus = _diag.lastStatus;

  _diag.freeHeap    = ESP.getFreeHeap();
  _diag.minFreeHeap = ESP.getMinFreeHeap();
  if (_mqttClient)  _diag.outboxSize = esp_mqtt_client_get_outbox_size(_mqttClient);

  bool wifiOk = checkWiFi();
  bool mqttOk = isMqttReallyConnected();
  String ip   = getLocalIP();

  _diag.lastStatus = savedStatus;
  _dbg->println(F("\n[LiteWIFI DIAGNOSTICO]"));
  _dbg->printf("FSM State   : %s | Sleeping: %d | Quedas Reais: %u\n",stateToString(_state), _isSleeping, _diag.unexpectedDisconnects);
  _dbg->printf("Wi-Fi STA   : %s | RSSI: %d dBm | IP: %s | LastReason: %u (%s)\n",wifiOk ? "CONECTADO" : "DESCONECTADO",getSignalQuality(), ip.c_str(),_diag.lastWifiReason, decodeWifiReason(_diag.lastWifiReason));
  _dbg->printf("MQTT URI    : %s | TLS: %s | ClientID: %s\n",_resolvedUri.c_str(), _cfg.useTls ? "ON" : "OFF", _resolvedClientId.c_str());
  _dbg->printf("MQTT Status : Started=%d | Connected=%d | SessionPresent=%d | Outbox=%d B\n",_diag.mqttStarted, mqttOk, _diag.sessionPresent, _diag.outboxSize);
  _dbg->printf("MQTT QoS 1  : LastPubId=%d | LastPubAckId=%d | MsgSeq=0x%04X\n",_diag.lastPubMsgId, _diag.lastPubAckMsgId, _msgSeq);
  _dbg->printf("MQTT Erros  : Type=%d (%s) | RC=%d (%s) | TLS=0x%X | Errno=%d\n",_diag.lastMqttErrType, decodeMqttErrorType(_diag.lastMqttErrType),_diag.lastConnectReturnCode, decodeMqttConnectCode(_diag.lastConnectReturnCode),_diag.lastTlsErr, _diag.lastSockErrno);
  _dbg->printf("TCP Seguro  : Open=%d | Sent=%lu | Ack=%lu | Unacked=%lu\n",_diag.tcpOpen,(unsigned long)_diag.tcpSentBytes,(unsigned long)_diag.tcpAckBytes,(unsigned long)_diag.tcpUnackedBytes);
  _dbg->printf("ESP32 Heap  : %u B livres (Min: %u B) | RTC Boots: %lu\n",_diag.freeHeap, _diag.minFreeHeap, (unsigned long)getRtcBootCount());
  _dbg->printf("NTP/RTC     : Synced=%d | Hora=%s\n", isTimeSynced(), getTimestamp().c_str());
  _dbg->printf("Ultimo Stat : %s\n", statusToString(_diag.lastStatus));
  _dbg->println(F("------\n"));
}

const char* LiteWIFI::decodeWifiReason(uint8_t reason)
{
  switch (reason) {
    case 0:   return "OK";
    case 1:   return "Nao especificado";
    case 2:   return "AUTH_EXPIRE (sessao expirada no AP)";
    case 3:   return "AUTH_LEAVE";
    case 4:   return "ASSOC_EXPIRE";
    case 5:   return "ASSOC_TOOMANY (AP lotado)";
    case 6:   return "NOT_AUTHED";
    case 7:   return "NOT_ASSOCED";
    case 8:   return "ASSOC_LEAVE";
    case 15:  return "4WAY_HANDSHAKE_TIMEOUT (senha ou sinal)";
    case 16:  return "GROUP_KEY_UPDATE_TIMEOUT";
    case 23:  return "802_1X_AUTH_FAILED";
    case 200: return "BEACON_TIMEOUT (AP fora de alcance)";
    case 201: return "NO_AP_FOUND (SSID nao encontrado)";
    case 202: return "AUTH_FAIL (falha de autenticacao/senha)";
    case 203: return "ASSOC_FAIL (falha de associacao)";
    case 204: return "HANDSHAKE_TIMEOUT";
    case 205: return "CONNECTION_FAIL";
    default:  return "Codigo 802.11 nao mapeado";
  }
}

const char* LiteWIFI::decodeMqttConnectCode(int rc) {
  switch (rc) {
    case MQTT_CONNECTION_ACCEPTED:                 return "Conexao aceita";
    case MQTT_CONNECTION_REFUSE_PROTOCOL:          return "Protocolo MQTT invalido";
    case MQTT_CONNECTION_REFUSE_ID_REJECTED:       return "ClientID rejeitado";
    case MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE:return "Broker indisponivel";
    case MQTT_CONNECTION_REFUSE_BAD_USERNAME:      return "Usuario invalido";
    case MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED:    return "Nao autorizado";
    default:                                       return "Codigo desconhecido";
  }
}

const char* LiteWIFI::decodeMqttErrorType(int errType) {
  switch (errType) {
    case MQTT_ERROR_TYPE_NONE:               return "Sem erro";
    case MQTT_ERROR_TYPE_TCP_TRANSPORT:      return "Erro de transporte TCP/TLS";
    case MQTT_ERROR_TYPE_CONNECTION_REFUSED: return "Conexao recusada pelo broker";
    default:                                 return "Erro desconhecido";
  }
}

const char* LiteWIFI::statusToString(LiteWIFIStatus st) {
  switch (st) {
    case LW_OK:                        return "OK";
    case LW_ERR_SLEEPING:              return "ERR_SLEEPING";
    case LW_ERR_WIFI_NOT_CONNECTED:    return "ERR_WIFI_NOT_CONNECTED";
    case LW_ERR_WEAK_SIGNAL:           return "ERR_WEAK_SIGNAL";
    case LW_ERR_INVALID_IP:            return "ERR_INVALID_IP";
    case LW_ERR_MQTT_NOT_STARTED:      return "ERR_MQTT_NOT_STARTED";
    case LW_ERR_MQTT_NOT_CONNECTED:    return "ERR_MQTT_NOT_CONNECTED";
    case LW_ERR_MQTT_OUTBOX_CONGESTED: return "ERR_MQTT_OUTBOX_CONGESTED";
    case LW_ERR_MQTT_PUB_FAILED:       return "ERR_MQTT_PUB_FAILED";
    case LW_ERR_MQTT_PUBACK_TIMEOUT:   return "ERR_MQTT_PUBACK_TIMEOUT";
    case LW_ERR_PAYLOAD_TOO_LARGE:     return "ERR_PAYLOAD_TOO_LARGE";
    case LW_ERR_TCP_NOT_CONNECTED:     return "ERR_TCP_NOT_CONNECTED";
    case LW_ERR_TCP_CONNECT_FAILED:    return "ERR_TCP_CONNECT_FAILED";
    case LW_ERR_TCP_SEND_FAILED:       return "ERR_TCP_SEND_FAILED";
    case LW_ERR_TCP_SOCKET_BROKEN:     return "ERR_TCP_SOCKET_BROKEN";
    case LW_ERR_MEMORY_LOW:            return "ERR_MEMORY_LOW";
    default:                           return "UNKNOWN";
  }
}

const char* LiteWIFI::stateToString(LiteWIFIState st) {
  switch (st) {
    case LW_UNINITIALIZED:    return "UNINITIALIZED";
    case LW_SLEEPING:         return "SLEEPING";
    case LW_NET_DISCONNECTED: return "NET_DISCONNECTED";
    case LW_NET_READY:        return "NET_READY";
    case LW_MQTT_READY:       return "MQTT_READY";
    case LW_RECOVERING:       return "RECOVERING";
    default:                  return "UNKNOWN";
  }
}

const char* LiteWIFI::mqttModeToString(LiteWIFIMqttMode mode) {
  switch (mode) {
    case LW_MQTT_PERSISTENT: return "PERSISTENT";
    case LW_MQTT_ON_DEMAND:  return "ON_DEMAND";
    default:                 return "UNKNOWN";
  }
}

const char* LiteWIFI::powerModeToString(LiteWIFIPowerMode mode) {
  switch (mode) {
    case LW_POWER_PERFORMANCE: return "PERFORMANCE";
    case LW_POWER_BALANCED:    return "BALANCED";
    case LW_POWER_ECO:         return "ECO";
    case LW_POWER_ULTRA_ECO:   return "ULTRA_ECO";
    default:                   return "UNKNOWN";
  }
}