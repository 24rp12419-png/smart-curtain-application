#include <Arduino.h>
#include <EEPROM.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266WiFi.h>
#include <WiFiClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <time.h>
#include "secrets.h"

#ifndef DEVICE_AUTH_TOKEN
#define DEVICE_AUTH_TOKEN ""
#endif

#ifndef SERVER_ROOT_CA_CERT
#define SERVER_ROOT_CA_CERT ""
#endif

namespace {

constexpr uint8_t RELAY_GROUP_1_PINS[] = {D1, D2};
constexpr uint8_t RELAY_GROUP_2_PINS[] = {D0, D5};
constexpr uint8_t AUTO_BUTTON_PIN = D7;
constexpr uint8_t DEPEND_BUTTON_PIN = D6;
constexpr uint8_t LDR_PIN = A0;
constexpr uint8_t RELAY_OFF_LEVEL = HIGH;
constexpr uint8_t RELAY_ON_LEVEL = LOW;

constexpr uint32_t EEPROM_SIZE = 64;
constexpr uint32_t SETTINGS_MAGIC = 0x43555254;
constexpr uint8_t SETTINGS_VERSION = 1;
constexpr uint8_t DEFAULT_LIGHT_THRESHOLD_PERCENT = 50;
constexpr uint16_t DEFAULT_GROUP_1_RUN_SECONDS = 10;
constexpr uint16_t DEFAULT_GROUP_2_RUN_SECONDS = 10;
constexpr uint16_t DEFAULT_GROUP_SHIFT_DELAY_SECONDS = 4;
constexpr uint16_t MAX_RUN_SECONDS = 300;
constexpr uint16_t MAX_GROUP_SHIFT_DELAY_SECONDS = 60;
constexpr uint16_t SENSOR_FAULT_LOW = 5;
constexpr uint16_t SENSOR_FAULT_HIGH = 1018;
constexpr uint32_t SENSOR_SAMPLE_INTERVAL_MS = 200;
constexpr uint32_t SENSOR_VALIDATION_INTERVAL_MS = 1000;
constexpr uint8_t SENSOR_VALIDATION_SAMPLES = 5;
constexpr uint32_t SETTINGS_POLL_INTERVAL_MS = 5000;
constexpr uint32_t COMMAND_POLL_INTERVAL_MS = 500;
constexpr uint32_t TELEMETRY_INTERVAL_MS = 1200;
constexpr uint32_t HTTP_TIMEOUT_MS = 300;
constexpr uint32_t BUTTON_DEBOUNCE_MS = 5;
constexpr uint32_t WIFI_SCAN_RETRY_INTERVAL_MS = 2000;
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 10000;

enum class RelayGroup : uint8_t {
  None = 0,
  Close = 1,
  Open = 2,
  Shift = 3
};

struct PersistedSettings {
  uint32_t magic;
  uint8_t version;
  uint8_t lightThresholdPercent;
  uint16_t group1RunSeconds;
  uint16_t group2RunSeconds;
  uint16_t groupShiftDelaySeconds;
};

struct DebouncedButton {
  uint8_t pin;
  bool stableHigh;
  bool lastReadingHigh;
  uint32_t changedAt;
  bool rawHigh;
};

uint8_t lightThresholdPercent = DEFAULT_LIGHT_THRESHOLD_PERCENT;
uint16_t group1RunSeconds = DEFAULT_GROUP_1_RUN_SECONDS;
uint16_t group2RunSeconds = DEFAULT_GROUP_2_RUN_SECONDS;
uint16_t groupShiftDelaySeconds = DEFAULT_GROUP_SHIFT_DELAY_SECONDS;
bool systemActive = false;
bool manualActive = false;
bool sensorMonitoring = false;
bool sensorFault = false;
bool sensorValidated = false;
bool sensorValidationTiming = false;
bool settingsLoaded = false;
bool groupStoppedBefore = false;
bool relay1On = false;
bool relay2On = false;
bool lowLightTiming = false;
bool lowLightWaitingCompleted = false;
bool automaticActionApplied = false;
bool automaticHighLight = false;
uint16_t rawLdrValue = 0;
uint8_t brightnessPercent = 0;
uint8_t sensorValidationSamples = 0;
uint8_t manualSequenceStep = 0;
uint32_t autoPressCount = 0;
uint32_t dependPressCount = 0;
RelayGroup activeGroup = RelayGroup::None;
RelayGroup pendingGroup = RelayGroup::None;
RelayGroup lastStoppedGroup = RelayGroup::None;
RelayGroup lastStartedGroup = RelayGroup::None;
uint32_t activeRunDurationMs = 0;
uint32_t relayStartedAt = 0;
uint32_t lastGroupStoppedAt = 0;
uint32_t interruptedRunRemainingMs = 0;
RelayGroup runCompensationTarget = RelayGroup::None;
uint32_t sensorValidationStartedAt = 0;
uint32_t lowLightStartedAt = 0;
uint32_t lastSensorSampleAt = 0;
uint32_t lastSettingsPollAt = 0;
uint32_t lastCommandPollAt = 0;
uint32_t lastTelemetryAt = 0;
String lastCommand = "BOOT_STOPPED";
String lastDeviceError = "";
DebouncedButton autoButton{AUTO_BUTTON_PIN, true, true, 0, true};
DebouncedButton dependButton{DEPEND_BUTTON_PIN, true, true, 0, true};

uint32_t group1RunDurationMs() {
  return static_cast<uint32_t>(group1RunSeconds) * 1000UL;
}

uint32_t group2RunDurationMs() {
  return static_cast<uint32_t>(group2RunSeconds) * 1000UL;
}

uint32_t groupShiftDelayMs() {
  return static_cast<uint32_t>(groupShiftDelaySeconds) * 1000UL;
}

void clearRunCompensation() {
  runCompensationTarget = RelayGroup::None;
  interruptedRunRemainingMs = 0;
}

void rememberRunCompensation(RelayGroup target, uint32_t now) {
  if (activeGroup == RelayGroup::None || target == activeGroup) {
    clearRunCompensation();
    return;
  }
  const uint32_t elapsed = now - relayStartedAt;
  runCompensationTarget = target;
  interruptedRunRemainingMs =
      elapsed >= activeRunDurationMs ? 0 : activeRunDurationMs - elapsed;
}

const char *groupName(RelayGroup group) {
  switch (group) {
    case RelayGroup::Close:
      return "GROUP_1";
    case RelayGroup::Open:
      return "GROUP_2";
    case RelayGroup::Shift:
      return "GROUP_SHIFT";
    default:
      return "NONE";
  }
}

const char *relayActionName() {
  if (activeGroup == RelayGroup::Close) {
    return "CLOSING";
  }
  if (activeGroup == RelayGroup::Open) {
    return "OPENING";
  }
  return "STOPPED";
}

const char *modeName() {
  if (systemActive) {
    return "AUTO";
  }
  if (manualActive) {
    return "MANUAL";
  }
  return "STOPPED";
}

void allRelaysOff() {
  for (uint8_t pin : RELAY_GROUP_1_PINS) {
    digitalWrite(pin, RELAY_OFF_LEVEL);
  }
  for (uint8_t pin : RELAY_GROUP_2_PINS) {
    digitalWrite(pin, RELAY_OFF_LEVEL);
  }
  relay1On = false;
  relay2On = false;
}

void saveSettingsToEeprom() {
  PersistedSettings stored = {};
  stored.magic = SETTINGS_MAGIC;
  stored.version = SETTINGS_VERSION;
  stored.lightThresholdPercent = lightThresholdPercent;
  stored.group1RunSeconds = group1RunSeconds;
  stored.group2RunSeconds = group2RunSeconds;
  stored.groupShiftDelaySeconds = groupShiftDelaySeconds;
  EEPROM.put(0, stored);
  if (!EEPROM.commit()) {
    Serial.println(F("ERROR: EEPROM settings commit failed"));
  }
}

void loadSettingsFromEeprom() {
  EEPROM.begin(EEPROM_SIZE);
  PersistedSettings stored = {};
  EEPROM.get(0, stored);
  const bool valid =
      stored.magic == SETTINGS_MAGIC &&
      stored.version == SETTINGS_VERSION &&
      stored.lightThresholdPercent <= 100 &&
      stored.group1RunSeconds >= 1 &&
      stored.group1RunSeconds <= MAX_RUN_SECONDS &&
      stored.group2RunSeconds >= 1 &&
      stored.group2RunSeconds <= MAX_RUN_SECONDS &&
      stored.groupShiftDelaySeconds >= 1 &&
      stored.groupShiftDelaySeconds <= MAX_GROUP_SHIFT_DELAY_SECONDS;
  if (valid) {
    lightThresholdPercent = stored.lightThresholdPercent;
    group1RunSeconds = stored.group1RunSeconds;
    group2RunSeconds = stored.group2RunSeconds;
    groupShiftDelaySeconds = stored.groupShiftDelaySeconds;
  }
  settingsLoaded = true;
}

void stopRelayGroup(uint32_t now) {
  const bool wasRunning = activeGroup != RelayGroup::None;
  const RelayGroup stoppedGroup = activeGroup;
  allRelaysOff();
  activeGroup = RelayGroup::None;
  activeRunDurationMs = 0;
  if (wasRunning) {
    lastStoppedGroup = stoppedGroup;
    groupStoppedBefore = true;
    lastGroupStoppedAt = now;
  }
}

uint32_t requestedRunDuration(RelayGroup group) {
  uint32_t duration = 0;
  if (group == RelayGroup::Close) {
    duration = group1RunDurationMs();
  } else if (group == RelayGroup::Open) {
    duration = group2RunDurationMs();
  } else {
    return 0;
  }
  if (runCompensationTarget != group) {
    return duration;
  }
  const uint32_t remaining = interruptedRunRemainingMs;
  clearRunCompensation();
  return remaining >= duration ? 0 : duration - remaining;
}

void startRelayGroup(RelayGroup group, uint32_t now, uint32_t runDuration) {
  if (sensorFault || runDuration == 0 || group == lastStartedGroup) {
    pendingGroup = RelayGroup::None;
    return;
  }
  allRelaysOff();
  if (group == RelayGroup::Close) {
    for (uint8_t pin : RELAY_GROUP_1_PINS) {
      digitalWrite(pin, RELAY_ON_LEVEL);
    }
    relay1On = true;
  } else {
    for (uint8_t pin : RELAY_GROUP_2_PINS) {
      digitalWrite(pin, RELAY_ON_LEVEL);
    }
    relay2On = true;
  }
  activeGroup = group;
  activeRunDurationMs = runDuration;
  relayStartedAt = now;
  pendingGroup = RelayGroup::None;
  lastStartedGroup = group;
}

void servicePendingGroup(uint32_t now) {
  if (pendingGroup == RelayGroup::None || activeGroup != RelayGroup::None ||
      sensorFault || !settingsLoaded || pendingGroup == lastStartedGroup) {
    return;
  }
  if (groupStoppedBefore && lastStoppedGroup != pendingGroup &&
      now - lastGroupStoppedAt < groupShiftDelayMs()) {
    return;
  }
  const RelayGroup requestedGroup = pendingGroup;
  const uint32_t runDuration = requestedRunDuration(requestedGroup);
  startRelayGroup(requestedGroup, now, runDuration);
}

void requestRelayGroup(RelayGroup group, uint32_t now) {
  if (group == RelayGroup::None) {
    if (activeGroup == RelayGroup::Close) {
      rememberRunCompensation(RelayGroup::Open, now);
    } else if (activeGroup == RelayGroup::Open) {
      rememberRunCompensation(RelayGroup::Close, now);
    } else if (pendingGroup != RelayGroup::None &&
               runCompensationTarget == pendingGroup) {
      clearRunCompensation();
    }
    pendingGroup = RelayGroup::None;
    stopRelayGroup(now);
    return;
  }
  if (sensorFault || !settingsLoaded) {
    pendingGroup = RelayGroup::None;
    stopRelayGroup(now);
    return;
  }
  if (group == lastStartedGroup) {
    pendingGroup = RelayGroup::None;
    return;
  }
  if (pendingGroup == group) {
    return;
  }
  if (activeGroup == group) {
    pendingGroup = RelayGroup::None;
    return;
  }
  if (runCompensationTarget != RelayGroup::None &&
      runCompensationTarget != group) {
    clearRunCompensation();
  }
  if (activeGroup != RelayGroup::None) {
    rememberRunCompensation(group, now);
    stopRelayGroup(now);
  }
  pendingGroup = group;
  servicePendingGroup(now);
}

void serviceActiveRelayGroup(uint32_t now) {
  if (activeGroup == RelayGroup::None) return;
  if (now - relayStartedAt >= activeRunDurationMs) {
    const RelayGroup completedGroup = activeGroup;
    allRelaysOff();
    activeGroup = RelayGroup::None;
    activeRunDurationMs = 0;
    groupStoppedBefore = true;
    lastStoppedGroup = completedGroup;
    lastGroupStoppedAt = now;
    if (manualActive) {
      manualSequenceStep =
          completedGroup == RelayGroup::Close ? 2 : 0;
    }
  }
}

void updateSensor(uint32_t now) {
  const uint16_t rawValue = static_cast<uint16_t>(analogRead(LDR_PIN));
  rawLdrValue = rawValue;
  brightnessPercent = static_cast<uint8_t>(
      constrain(map(static_cast<long>(rawValue), 1023L, 0L, 0L, 100L), 0L, 100L));

  const bool fault = rawValue <= SENSOR_FAULT_LOW || rawValue >= SENSOR_FAULT_HIGH;
  if (fault) {
    if (!sensorFault) {
      Serial.printf("Sensor fault: A0 raw reading %u\n",
                    static_cast<unsigned int>(rawValue));
    }
    sensorFault = true;
    sensorValidated = false;
    sensorValidationTiming = false;
    sensorValidationSamples = 0;
    clearRunCompensation();
    pendingGroup = RelayGroup::None;
    if (activeGroup != RelayGroup::None) {
      stopRelayGroup(now);
    } else {
      allRelaysOff();
    }
    return;
  }

  sensorFault = false;
  if (!sensorValidated) {
    if (!sensorValidationTiming) {
      sensorValidationTiming = true;
      sensorValidationStartedAt = now;
      sensorValidationSamples = 0;
    }
    if (sensorValidationSamples < SENSOR_VALIDATION_SAMPLES) {
      ++sensorValidationSamples;
    }
    if (sensorValidationSamples >= SENSOR_VALIDATION_SAMPLES &&
        now - sensorValidationStartedAt >= SENSOR_VALIDATION_INTERVAL_MS) {
      sensorValidated = true;
      sensorValidationTiming = false;
      Serial.println(F("LDR sensor validated"));
    }
  }
}

void updateAutomaticSensorCondition(uint32_t now) {
  if (sensorFault || !sensorValidated) {
    return;
  }

  const bool highLight = brightnessPercent >= lightThresholdPercent;
  if (highLight) {
    if (!automaticHighLight) {
      lowLightTiming = false;
      lowLightWaitingCompleted = false;
      automaticActionApplied = false;
    }
    automaticHighLight = true;
    return;
  }

  if (automaticHighLight) {
    lowLightTiming = false;
  }
  automaticHighLight = false;
  if (!lowLightTiming) {
    lowLightTiming = true;
    lowLightStartedAt = now;
    lowLightWaitingCompleted = false;
    automaticActionApplied = false;
  }
  if (!lowLightWaitingCompleted &&
      now - lowLightStartedAt >= group1RunDurationMs()) {
    lowLightWaitingCompleted = true;
    automaticActionApplied = false;
  }
}

void handleAutomaticMode(uint32_t now) {
  if (!systemActive) {
    return;
  }
  if (sensorFault || !sensorValidated) {
    lowLightTiming = false;
    return;
  }
  if (automaticHighLight) {
    if (!automaticActionApplied) {
      automaticActionApplied = true;
      requestRelayGroup(RelayGroup::Close, now);
    }
    return;
  }
  if (activeGroup == RelayGroup::Close || pendingGroup == RelayGroup::Close) {
    requestRelayGroup(RelayGroup::None, now);
  }
  if (lowLightWaitingCompleted && !automaticActionApplied) {
    automaticActionApplied = true;
    requestRelayGroup(RelayGroup::Open, now);
  }
}

void beginAutomaticMode(uint32_t now) {
  manualActive = false;
  systemActive = true;
  sensorMonitoring = true;
  lastSensorSampleAt = 0;
  automaticActionApplied = false;
  manualSequenceStep = 0;
  stopRelayGroup(now);
  clearRunCompensation();
  lastCommand = "AUTOMATIC_ON";
}

void stopSystem(uint32_t now) {
  systemActive = false;
  manualActive = false;
  manualSequenceStep = 0;
  pendingGroup = RelayGroup::None;
  stopRelayGroup(now);
  clearRunCompensation();
  lastCommand = "STOPPED";
}

void beginManualMode(uint32_t now) {
  systemActive = false;
  manualActive = true;
  manualSequenceStep = 0;
  stopRelayGroup(now);
  clearRunCompensation();
  lastCommand = "DEPEND";
}

bool advanceManualSequence(uint32_t now) {
  if (!manualActive) {
    beginManualMode(now);
  }
  switch (manualSequenceStep) {
    case 0:
      requestRelayGroup(RelayGroup::Close, now);
      manualSequenceStep = 1;
      break;
    case 1:
      requestRelayGroup(RelayGroup::None, now);
      manualSequenceStep = 2;
      break;
    case 2:
      requestRelayGroup(RelayGroup::Open, now);
      manualSequenceStep = 3;
      break;
    default:
      requestRelayGroup(RelayGroup::None, now);
      manualSequenceStep = 0;
      break;
  }
  lastDeviceError = "";
  return true;
}

void handleButtons(uint32_t now) {
  autoButton.rawHigh = digitalRead(AUTO_BUTTON_PIN) == HIGH;
  if (autoButton.rawHigh != autoButton.lastReadingHigh) {
    autoButton.lastReadingHigh = autoButton.rawHigh;
    autoButton.changedAt = now;
  }
  if (!autoButton.rawHigh &&
      now - autoButton.changedAt >= BUTTON_DEBOUNCE_MS &&
      autoButton.stableHigh) {
    autoButton.stableHigh = false;
    ++autoPressCount;
    Serial.println(F("AUTOMATIC button press detected"));
    if (systemActive) stopSystem(now);
    else beginAutomaticMode(now);
  } else if (autoButton.rawHigh &&
             now - autoButton.changedAt >= BUTTON_DEBOUNCE_MS &&
             !autoButton.stableHigh) {
    autoButton.stableHigh = true;
  }

  dependButton.rawHigh = digitalRead(DEPEND_BUTTON_PIN) == HIGH;
  if (dependButton.rawHigh != dependButton.lastReadingHigh) {
    dependButton.lastReadingHigh = dependButton.rawHigh;
    dependButton.changedAt = now;
  }
  if (!dependButton.rawHigh &&
      now - dependButton.changedAt >= BUTTON_DEBOUNCE_MS &&
      dependButton.stableHigh) {
    dependButton.stableHigh = false;
    ++dependPressCount;
    Serial.println(F("S2 / DEPEND button press detected"));
    if (!systemActive) {
      advanceManualSequence(now);
      lastCommand = "D6_DEPEND";
    }
  } else if (dependButton.rawHigh &&
             now - dependButton.changedAt >= BUTTON_DEBOUNCE_MS &&
             !dependButton.stableHigh) {
    dependButton.stableHigh = true;
  }
}

String escapeJson(const String &value) {
  String escaped;
  escaped.reserve(value.length() + 8);
  for (size_t index = 0; index < value.length(); ++index) {
    const char character = value[index];
    if (character == '"' || character == '\\') {
      escaped += '\\';
    }
    if (character == '\n') {
      escaped += F("\\n");
    } else if (character != '\r') {
      escaped += character;
    }
  }
  return escaped;
}

bool jsonGetString(const String &json, const char *key, String &value) {
  const String marker = String("\"") + key + "\"";
  int index = json.indexOf(marker);
  if (index < 0) {
    return false;
  }
  index = json.indexOf(':', index + marker.length());
  if (index < 0) {
    return false;
  }
  const int quoteStart = json.indexOf('"', index + 1);
  if (quoteStart < 0) {
    return false;
  }
  const int quoteEnd = json.indexOf('"', quoteStart + 1);
  if (quoteEnd < 0) {
    return false;
  }
  value = json.substring(quoteStart + 1, quoteEnd);
  return true;
}

bool jsonGetStringOrNumber(const String &json, const char *key, String &value) {
  const String marker = String("\"") + key + "\"";
  int index = json.indexOf(marker);
  if (index < 0) {
    return false;
  }
  index = json.indexOf(':', index + marker.length());
  if (index < 0) {
    return false;
  }
  ++index;
  while (index < static_cast<int>(json.length()) &&
         (json[index] == ' ' || json[index] == '\t')) {
    ++index;
  }
  if (index < static_cast<int>(json.length()) && json[index] == '"') {
    const int end = json.indexOf('"', index + 1);
    if (end < 0) {
      return false;
    }
    value = json.substring(index + 1, end);
    return true;
  }
  const int start = index;
  while (index < static_cast<int>(json.length()) &&
         json[index] >= '0' && json[index] <= '9') {
    ++index;
  }
  if (index == start) {
    return false;
  }
  value = json.substring(start, index);
  return true;
}

bool jsonGetUnsigned(const String &json, const char *key, uint32_t minimum,
                     uint32_t maximum, uint32_t &value) {
  const String marker = String("\"") + key + "\"";
  int index = json.indexOf(marker);
  if (index < 0) {
    return false;
  }
  index = json.indexOf(':', index + marker.length());
  if (index < 0) {
    return false;
  }
  ++index;
  while (index < static_cast<int>(json.length()) &&
         (json[index] == ' ' || json[index] == '\t')) {
    ++index;
  }
  if (index >= static_cast<int>(json.length()) ||
      json[index] < '0' || json[index] > '9') {
    return false;
  }
  uint32_t parsed = 0;
  while (index < static_cast<int>(json.length()) &&
         json[index] >= '0' && json[index] <= '9') {
    const uint32_t digit = static_cast<uint32_t>(json[index] - '0');
    if (parsed > (maximum - digit) / 10U) {
      return false;
    }
    parsed = parsed * 10U + digit;
    ++index;
  }
  if (parsed < minimum || parsed > maximum) {
    return false;
  }
  value = parsed;
  return true;
}

template <typename Client>
bool beginAuthorizedHttp(HTTPClient &http, Client &client,
                         const String &url, const char *operation) {
  if (!http.begin(client, url)) {
    lastDeviceError = String("Unable to initialize ") + operation + " request";
    return false;
  }
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (DEVICE_AUTH_TOKEN[0] != '\0') {
    http.addHeader(F("Authorization"),
                   String(F("Bearer ")) + DEVICE_AUTH_TOKEN);
  }
  return true;
}

template <typename Client>
bool postJsonWithClient(Client &client, const String &url,
                        const String &payload) {
  HTTPClient http;
  if (!beginAuthorizedHttp(http, client, url, "HTTP")) {
    return false;
  }
  http.addHeader(F("Content-Type"), F("application/json"));
  const int responseCode = http.POST(payload);
  const String response = responseCode > 0 ? http.getString() : "";
  http.end();
  if (responseCode < 200 || responseCode >= 300) {
    lastDeviceError = responseCode > 0
                          ? String("HTTP POST failed with status ") + responseCode
                          : String("HTTP POST failed: ") + HTTPClient::errorToString(responseCode);
    Serial.println(lastDeviceError);
    return false;
  }
  (void)response;
  lastDeviceError = "";
  return true;
}

template <typename Client>
int getJsonWithClient(Client &client, const String &url, String &body) {
  HTTPClient http;
  if (!beginAuthorizedHttp(http, client, url, "HTTP")) {
    return 0;
  }
  const int responseCode = http.GET();
  body = responseCode > 0 ? http.getString() : "";
  http.end();
  return responseCode;
}

bool serverClockReady() {
  return time(nullptr) >= 1704067200;
}

bool postJson(const char *path, const String &payload) {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }
  const String url = String(SERVER_BASE_URL) + path;
  if (!url.startsWith(F("https://"))) {
    WiFiClient client;
    return postJsonWithClient(client, url, payload);
  }
  if (SERVER_ROOT_CA_CERT[0] == '\0') {
    lastDeviceError = "HTTPS root certificate is not configured";
    return false;
  }
  if (!serverClockReady()) {
    lastDeviceError = "Waiting for network time synchronization";
    return false;
  }
  BearSSL::X509List trustAnchor(SERVER_ROOT_CA_CERT);
  BearSSL::WiFiClientSecure client;
  client.setTrustAnchors(&trustAnchor);
  client.setBufferSizes(512, 512);
  client.setTimeout(HTTP_TIMEOUT_MS);
  return postJsonWithClient(client, url, payload);
}

int getJson(const String &url, String &body) {
  if (WiFi.status() != WL_CONNECTED) {
    return 0;
  }
  if (!url.startsWith(F("https://"))) {
    WiFiClient client;
    return getJsonWithClient(client, url, body);
  }
  if (SERVER_ROOT_CA_CERT[0] == '\0') {
    lastDeviceError = "HTTPS root certificate is not configured";
    return 0;
  }
  if (!serverClockReady()) {
    lastDeviceError = "Waiting for network time synchronization";
    return 0;
  }
  BearSSL::X509List trustAnchor(SERVER_ROOT_CA_CERT);
  BearSSL::WiFiClientSecure client;
  client.setTrustAnchors(&trustAnchor);
  client.setBufferSizes(512, 512);
  client.setTimeout(HTTP_TIMEOUT_MS);
  return getJsonWithClient(client, url, body);
}

String buildStatusJson(uint32_t now) {
  uint32_t countdownMs = 0;
  RelayGroup countdownGroup = RelayGroup::None;
  if (activeGroup != RelayGroup::None) {
    const uint32_t elapsed = now - relayStartedAt;
    countdownMs = elapsed >= activeRunDurationMs ? 0 : activeRunDurationMs - elapsed;
    countdownGroup = activeGroup;
  } else if (pendingGroup != RelayGroup::None && groupStoppedBefore &&
             lastStoppedGroup != pendingGroup) {
    const uint32_t elapsed = now - lastGroupStoppedAt;
    const uint32_t delayMs = groupShiftDelayMs();
    countdownMs = elapsed >= delayMs ? 0 : delayMs - elapsed;
    countdownGroup = RelayGroup::Shift;
  }
  const uint32_t countdownSeconds =
      (countdownMs + 999U) / 1000U;
  const String statusMessage =
      !sensorMonitoring
          ? "LDR monitoring disabled in MANUAL/STOPPED"
          : (sensorFault
                 ? "FAULT: LDR input out of range"
                 : (sensorValidated ? "LDR sensor validated"
                                    : "Validating LDR sensor"));
  String json;
  json.reserve(640);
  json += F("{\"online\":true,\"mode\":\"");
  json += modeName();
  json += F("\",\"systemActive\":");
  json += systemActive ? F("true") : F("false");
  json += F(",\"systemRunning\":");
  json += systemActive ? F("true") : F("false");
  json += F(",\"sensorMonitoring\":");
  json += sensorMonitoring ? F("true") : F("false");
  json += F(",\"sensorOk\":");
  json += sensorMonitoring && !sensorFault ? F("true") : F("false");
  json += F(",\"sensorMessage\":\"");
  json += escapeJson(statusMessage);
  json += F("\",\"sensorFault\":");
  json += sensorMonitoring && sensorFault ? F("true") : F("false");
  json += F(",\"sensorValidated\":");
  json += sensorMonitoring && sensorValidated ? F("true") : F("false");
  json += F(",\"ldrRaw\":");
  json += String(rawLdrValue);
  json += F(",\"brightnessPercent\":");
  json += String(brightnessPercent);
  json += F(",\"brightness\":");
  json += String(brightnessPercent);
  json += F(",\"relayAction\":\"");
  json += relayActionName();
  json += F("\",\"relayState\":");
  json += (relay1On || relay2On) ? F("true") : F("false");
  json += F(",\"relayForward\":");
  json += relay1On ? F("true") : F("false");
  json += F(",\"relayReverse\":");
  json += relay2On ? F("true") : F("false");
  json += F(",\"manualStep\":");
  json += String(manualSequenceStep);
  json += F(",\"autoPinHigh\":");
  json += autoButton.rawHigh ? F("true") : F("false");
  json += F(",\"autoPressCount\":");
  json += String(autoPressCount);
  json += F(",\"dependPinHigh\":");
  json += dependButton.rawHigh ? F("true") : F("false");
  json += F(",\"dependPressCount\":");
  json += String(dependPressCount);
  json += F(",\"openLimit\":null,\"closeLimit\":null");
  json += F(",\"relayCountdownSeconds\":");
  json += String(countdownSeconds);
  json += F(",\"relayCountdownGroup\":\"");
  json += groupName(countdownGroup);
  json += F("\",\"lastCommand\":\"");
  json += escapeJson(lastCommand);
  json += F("\",\"lastDeviceError\":\"");
  json += escapeJson(lastDeviceError);
  json += F("\",\"settings\":{\"lightThresholdPercent\":");
  json += String(lightThresholdPercent);
  json += F(",\"group1RunSeconds\":");
  json += String(group1RunSeconds);
  json += F(",\"group2RunSeconds\":");
  json += String(group2RunSeconds);
  json += F(",\"groupShiftDelaySeconds\":");
  json += String(groupShiftDelaySeconds);
  json += F("}}");
  return json;
}

bool applyServerSettings(const String &body) {
  uint32_t threshold = 0;
  uint32_t closeSeconds = 0;
  uint32_t openSeconds = 0;
  uint32_t shiftSeconds = 0;
  if (!jsonGetUnsigned(body, "lightThresholdPercent", 0, 100, threshold) ||
      !jsonGetUnsigned(body, "group1RunSeconds", 1, MAX_RUN_SECONDS, closeSeconds) ||
      !jsonGetUnsigned(body, "group2RunSeconds", 1, MAX_RUN_SECONDS, openSeconds) ||
      !jsonGetUnsigned(body, "groupShiftDelaySeconds", 1,
                       MAX_GROUP_SHIFT_DELAY_SECONDS, shiftSeconds)) {
    lastDeviceError = "Server returned invalid settings";
    Serial.println(lastDeviceError);
    return false;
  }
  const bool changed =
      lightThresholdPercent != threshold ||
      group1RunSeconds != closeSeconds ||
      group2RunSeconds != openSeconds ||
      groupShiftDelaySeconds != shiftSeconds;
  lightThresholdPercent = static_cast<uint8_t>(threshold);
  group1RunSeconds = static_cast<uint16_t>(closeSeconds);
  group2RunSeconds = static_cast<uint16_t>(openSeconds);
  groupShiftDelaySeconds = static_cast<uint16_t>(shiftSeconds);
  if (activeGroup == RelayGroup::Close) {
    activeRunDurationMs = group1RunDurationMs();
  } else if (activeGroup == RelayGroup::Open) {
    activeRunDurationMs = group2RunDurationMs();
  }
  if (changed) {
    saveSettingsToEeprom();
    Serial.println(F("Settings synchronized from server"));
  }
  lastDeviceError = "";
  return true;
}

void pollServerSettings(uint32_t now) {
  if (now - lastSettingsPollAt < SETTINGS_POLL_INTERVAL_MS ||
      WiFi.status() != WL_CONNECTED) {
    return;
  }
  lastSettingsPollAt = now;
  const String url = String(SERVER_BASE_URL) + "/api/device/settings";
  String body;
  const int responseCode = getJson(url, body);
  if (responseCode == 0) {
    return;
  }
  if (responseCode != HTTP_CODE_OK) {
    lastDeviceError = responseCode > 0
                          ? String("Settings request failed with status ") + responseCode
                          : String("Settings request failed: ") + HTTPClient::errorToString(responseCode);
    return;
  }
  applyServerSettings(body);
}

void acknowledgeCommand(const String &commandId, bool success,
                        const String &message) {
  if (commandId.isEmpty()) {
    return;
  }
  String payload = F("{\"commandId\":\"");
  payload += escapeJson(commandId);
  payload += F("\",\"success\":");
  payload += success ? F("true") : F("false");
  payload += F(",\"error\":\"");
  payload += escapeJson(message);
  payload += F("\"}");
  postJson("/api/device/ack", payload);
}

void applyCommand(const String &commandId, const String &action, uint32_t now) {
  bool success = true;
  String message = "Command applied";
  if (action == "START" || action == "AUTOMATIC" || action == "AUTO_ON") {
    beginAutomaticMode(now);
  } else if (action == "STOP" || action == "AUTO_OFF") {
    stopSystem(now);
  } else if (action == "DEPEND" || action == "MANUAL" || action == "S2") {
    if (systemActive) {
      success = false;
      message = "Stop AUTOMATIC before using DEPEND";
    } else if (!advanceManualSequence(now)) {
      success = false;
      message = lastDeviceError;
    } else {
      lastCommand = "DEPEND";
    }
  } else {
    success = false;
    message = "Unsupported command";
  }
  if (!success) {
    lastDeviceError = message;
  }
  acknowledgeCommand(commandId, success, message);
}

void pollServerCommand(uint32_t now) {
  if (now - lastCommandPollAt < COMMAND_POLL_INTERVAL_MS ||
      WiFi.status() != WL_CONNECTED) {
    return;
  }
  lastCommandPollAt = now;
  const String url = String(SERVER_BASE_URL) + "/api/device/next-command";
  String body;
  const int responseCode = getJson(url, body);
  if (responseCode == 0) {
    return;
  }
  if (responseCode == HTTP_CODE_NO_CONTENT) {
    return;
  }
  if (responseCode != HTTP_CODE_OK) {
    if (responseCode > 0) {
      lastDeviceError = String("Command request failed with status ") + responseCode;
    } else {
      lastDeviceError = String("Command request failed: ") + HTTPClient::errorToString(responseCode);
    }
    return;
  }
  String commandId;
  String action;
  if (!jsonGetStringOrNumber(body, "id", commandId) ||
      !jsonGetString(body, "command", action)) {
    return;
  }
  applyCommand(commandId, action, now);
}

void sendTelemetry(uint32_t now) {
  if (now - lastTelemetryAt < TELEMETRY_INTERVAL_MS ||
      WiFi.status() != WL_CONNECTED) {
    return;
  }
  lastTelemetryAt = now;
  postJson("/api/device/telemetry", buildStatusJson(now));
}

void serviceWifi(uint32_t now) {
  static bool ntpConfigured = false;
  if (WiFi.status() == WL_CONNECTED && !ntpConfigured) {
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    ntpConfigured = true;
  }

  static const char *ssids[] = {
      WIFI_SSID, WIFI_SSID_2, WIFI_SSID_3, WIFI_SSID_4};
  static const char *passwords[] = {
      WIFI_PASSWORD, WIFI_PASSWORD_2, WIFI_PASSWORD_3, WIFI_PASSWORD_4};
  static const size_t networkCount = sizeof(ssids) / sizeof(ssids[0]);
  static bool initialized = false;
  static bool scanInProgress = false;
  static bool connectionPending = false;
  static bool wasConnected = false;
  static bool hasScanStarted = false;
  static uint8_t attemptedNetworkMask = 0;
  static int activeNetwork = -1;
  static int connectingNetwork = -1;
  static uint32_t lastScanAt = 0;
  static uint32_t connectionStartedAt = 0;

  if (!initialized) {
    WiFi.mode(WIFI_STA);
    initialized = true;
  }

  if (WiFi.status() == WL_CONNECTED) {
    if (!wasConnected) {
      Serial.printf("Wi-Fi connected: %s\n",
                    WiFi.localIP().toString().c_str());
      wasConnected = true;
      connectionPending = false;
      activeNetwork = connectingNetwork;
      if (activeNetwork < 0) {
        const String connectedSsid = WiFi.SSID();
        for (size_t network = 0; network < networkCount; ++network) {
          if (connectedSsid == ssids[network]) {
            activeNetwork = static_cast<int>(network);
            break;
          }
        }
      }
      connectingNetwork = -1;
      attemptedNetworkMask = 0;
    }
    return;
  }

  if (wasConnected) {
    if (activeNetwork >= 0) {
      attemptedNetworkMask |=
          static_cast<uint8_t>(1U << activeNetwork);
      Serial.printf("Wi-Fi network %u disconnected; trying another\n",
                    static_cast<unsigned int>(activeNetwork + 1));
    } else {
      Serial.println(F("Wi-Fi disconnected; searching configured networks"));
    }
    wasConnected = false;
    connectionPending = false;
    activeNetwork = -1;
    connectingNetwork = -1;
    hasScanStarted = false;
  }

  if (connectionPending) {
    const wl_status_t status = WiFi.status();
    if (status != WL_CONNECT_FAILED && status != WL_NO_SSID_AVAIL &&
        now - connectionStartedAt < WIFI_CONNECT_TIMEOUT_MS) {
      return;
    }
    if (connectingNetwork >= 0) {
      attemptedNetworkMask |=
          static_cast<uint8_t>(1U << connectingNetwork);
      Serial.printf("Wi-Fi network %u failed; trying another\n",
                    static_cast<unsigned int>(connectingNetwork + 1));
    } else {
      Serial.println(F("Wi-Fi connection failed; searching again"));
    }
    WiFi.disconnect();
    connectionPending = false;
    connectingNetwork = -1;
    hasScanStarted = false;
  }

  if (scanInProgress) {
    const int8_t resultCount = WiFi.scanComplete();
    if (resultCount == WIFI_SCAN_RUNNING) {
      return;
    }
    scanInProgress = false;
    if (resultCount < 0) {
      WiFi.scanDelete();
      Serial.println(F("Wi-Fi scan failed; will retry"));
      lastScanAt = now;
      hasScanStarted = true;
      return;
    }

    int selectedNetwork = -1;
    int32_t strongestSignal = -1000;
    for (size_t network = 0; network < networkCount; ++network) {
      if (attemptedNetworkMask & static_cast<uint8_t>(1U << network)) {
        continue;
      }
      for (int scan = 0; scan < resultCount; ++scan) {
        if (WiFi.SSID(scan) == ssids[network] &&
            WiFi.RSSI(scan) > strongestSignal) {
          selectedNetwork = static_cast<int>(network);
          strongestSignal = WiFi.RSSI(scan);
        }
      }
    }
    WiFi.scanDelete();

    if (selectedNetwork >= 0) {
      Serial.printf("Found configured Wi-Fi network %u; connecting\n",
                    static_cast<unsigned int>(selectedNetwork + 1));
      WiFi.begin(ssids[selectedNetwork], passwords[selectedNetwork]);
      connectionStartedAt = now;
      connectingNetwork = selectedNetwork;
      connectionPending = true;
      return;
    }

    if (attemptedNetworkMask != 0) {
      Serial.println(F("Tried available networks; restarting search"));
      attemptedNetworkMask = 0;
    } else {
      Serial.println(F("No configured Wi-Fi networks found; will retry"));
    }
    lastScanAt = now;
    hasScanStarted = true;
    return;
  }

  if (hasScanStarted &&
      now - lastScanAt < WIFI_SCAN_RETRY_INTERVAL_MS) {
    return;
  }

  Serial.println(F("Scanning for configured Wi-Fi networks"));
  const int8_t scanStatus = WiFi.scanNetworks(true);
  if (scanStatus == WIFI_SCAN_RUNNING || scanStatus >= 0) {
    scanInProgress = true;
  } else {
    Serial.println(F("Unable to start Wi-Fi scan; will retry"));
    lastScanAt = now;
    hasScanStarted = true;
  }
}

}  // namespace

void setup() {
  for (uint8_t pin : RELAY_GROUP_1_PINS) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, RELAY_OFF_LEVEL);
  }
  for (uint8_t pin : RELAY_GROUP_2_PINS) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, RELAY_OFF_LEVEL);
  }
  allRelaysOff();

  Serial.begin(115200);
  delay(10);
  loadSettingsFromEeprom();

  pinMode(AUTO_BUTTON_PIN, INPUT_PULLUP);
  pinMode(DEPEND_BUTTON_PIN, INPUT_PULLUP);
  const uint32_t now = millis();
  autoButton.stableHigh = autoButton.lastReadingHigh =
      autoButton.rawHigh = digitalRead(AUTO_BUTTON_PIN) == HIGH;
  autoButton.changedAt = now;
  dependButton.stableHigh = dependButton.lastReadingHigh =
      dependButton.rawHigh = digitalRead(DEPEND_BUTTON_PIN) == HIGH;
  dependButton.changedAt = now;

  systemActive = false;
  manualActive = false;
  sensorMonitoring = true;
  activeGroup = RelayGroup::None;
  pendingGroup = RelayGroup::None;
  serviceWifi(millis());
  Serial.println(F("Relay controller ready in STOPPED mode"));
}

void loop() {
  const uint32_t now = millis();
  if (now - lastSensorSampleAt >= SENSOR_SAMPLE_INTERVAL_MS ||
      lastSensorSampleAt == 0) {
    lastSensorSampleAt = now;
    updateSensor(now);
    updateAutomaticSensorCondition(now);
  }

  handleButtons(now);
  serviceActiveRelayGroup(now);
  handleAutomaticMode(now);
  servicePendingGroup(now);

  serviceWifi(now);

  pollServerSettings(now);
  pollServerCommand(now);
  sendTelemetry(now);
  delay(10);
}
