#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <LittleFS.h>
#include <EEPROM.h>
#include "recovery_manager.h"

// Local-only Smart Curtain controller.
// Board: ESP8266 NodeMCU, 4-channel active-LOW relay module.
static const char* AP_SSID = "PLACIDE_SMART_CURTAIN";
static const char* AP_PASSWORD = "12345678";

constexpr uint8_t CLOSE_PINS[] = {D1, D2};
constexpr uint8_t OPEN_PINS[]  = {D0, D5};
constexpr uint8_t AUTO_BUTTON = D7;
constexpr uint8_t DEPEND_BUTTON = D6;
constexpr uint8_t LDR_PIN = A0;
constexpr uint8_t RELAY_ON = LOW;
constexpr uint8_t RELAY_OFF = HIGH;
constexpr uint16_t EEPROM_BYTES = 256;
constexpr uint32_t DEFAULT_CLOSE_MS = 10000UL;
constexpr uint32_t DEFAULT_OPEN_MS = 10000UL;
constexpr uint32_t DEFAULT_SHIFT_MS = 4000UL;

ESP8266WebServer server(80);
RecoveryManager recovery;
uint32_t closeMs = DEFAULT_CLOSE_MS;
uint32_t openMs = DEFAULT_OPEN_MS;
uint32_t shiftMs = DEFAULT_SHIFT_MS;
uint8_t thresholdPercent = 50;
uint32_t motorStartedAt = 0;
uint32_t motorDuration = 0;
uint8_t activeGroup = 0; // 0 stopped, 1 close, 2 open
uint8_t manualStep = 0;
uint32_t lastSensorAt = 0;
uint32_t lowLightStartedAt = 0;
uint8_t lastAutoAction = 0; // 0 none, 1 close already triggered, 2 open already triggered
uint16_t ldrRaw = 0;
uint8_t brightness = 0;
bool sensorFault = false;
bool sensorValidated = false;
uint8_t sensorSamples = 0;
uint32_t sensorValidationStartedAt = 0;
bool autoEnabled = false;
bool manualMode = false;
bool previousAutoButton = HIGH;
bool previousDependButton = HIGH;
uint32_t debounceAutoAt = 0;
uint32_t debounceDependAt = 0;
String lastCommand = "BOOT";
String lastError = "";

void allRelaysOff() {
  for (uint8_t pin : CLOSE_PINS) digitalWrite(pin, RELAY_OFF);
  for (uint8_t pin : OPEN_PINS) digitalWrite(pin, RELAY_OFF);
  activeGroup = 0;
  motorDuration = 0;
}

void startGroup(uint8_t group, uint32_t durationMs) {
  if (recovery.needsDecision() || sensorFault || durationMs == 0) return;
  allRelaysOff();
  bool recorded = false;
  if (group == 1) recorded = recovery.startClose(durationMs);
  else if (group == 2) recorded = recovery.startOpen(durationMs);
  else return;
  if (!recorded) {
    lastError = "Could not save operation to EEPROM; motor kept OFF";
    return;
  }
  // EEPROM commit above must finish before motor power is applied.
  const uint8_t* pins = group == 1 ? CLOSE_PINS : OPEN_PINS;
  for (uint8_t pin : pins) digitalWrite(pin, RELAY_ON);
  activeGroup = group;
  motorStartedAt = millis();
  motorDuration = durationMs;
  lastCommand = group == 1 ? "CLOSE" : "OPEN";
}

void stopMotor(bool markInterruptedAsAcknowledged = false) {
  allRelaysOff();
  if (markInterruptedAsAcknowledged && recovery.needsDecision()) recovery.acknowledgeInterrupted();
  else recovery.stop();
  lastCommand = "STOP";
}

String stateJson() {
  const uint32_t remain = activeGroup && millis() - motorStartedAt < motorDuration
      ? motorDuration - (millis() - motorStartedAt) : 0;
  String s = "{";
  s += "\"online\":true,";
  s += "\"mode\":\""; s += recovery.needsDecision() ? "RECOVERY" : (autoEnabled ? "AUTO" : (manualMode ? "MANUAL" : "STOPPED")); s += "\",";
  s += "\"systemRunning\":"; s += autoEnabled ? "true" : "false"; s += ",";
  s += "\"sensorMonitoring\":true,";
  s += "\"sensorOk\":"; s += (!sensorFault && sensorValidated) ? "true" : "false"; s += ",";
  s += "\"sensorStatus\":\""; s += sensorFault ? "FAULT" : (sensorValidated ? "OK" : "VALIDATING"); s += "\",";
  s += "\"sensorMessage\":\""; s += sensorFault ? "Check LDR wiring / A0 range" : (sensorValidated ? "LDR sensor validated" : "Validating LDR signal"); s += "\",";
  s += "\"sensorFault\":"; s += sensorFault ? "true" : "false"; s += ",";
  s += "\"sensorValidated\":"; s += sensorValidated ? "true" : "false"; s += ",";
  s += "\"ldrRaw\":"; s += ldrRaw; s += ",";
  s += "\"brightness\":"; s += brightness; s += ",";
  s += "\"brightnessPercent\":"; s += brightness; s += ",";
  s += "\"relayForward\":"; s += activeGroup == 1 ? "true" : "false"; s += ",";
  s += "\"relayReverse\":"; s += activeGroup == 2 ? "true" : "false"; s += ",";
  s += "\"relayState\":"; s += activeGroup ? "true" : "false"; s += ",";
  s += "\"motorState\":\""; s += activeGroup == 1 ? "CLOSING" : (activeGroup == 2 ? "OPENING" : "STOPPED"); s += "\",";
  s += "\"relayAction\":\""; s += activeGroup == 1 ? "CLOSING" : (activeGroup == 2 ? "OPENING" : "STOPPED"); s += "\",";
  s += "\"relayCountdownSeconds\":"; s += activeGroup ? (remain + 999) / 1000 : 0; s += ",";
  s += "\"relayCountdownGroup\":\""; s += activeGroup == 1 ? "GROUP_1" : (activeGroup == 2 ? "GROUP_2" : "NONE"); s += "\",";
  s += "\"manualStep\":"; s += manualStep; s += ",";
  s += "\"openLimit\":null,\"closeLimit\":null,";
  s += "\"lastCommand\":\""; s += lastCommand; s += "\",";
  s += "\"lastDeviceError\":\""; s += lastError; s += "\",";
  s += "\"recoveryRequired\":"; s += recovery.needsDecision() ? "true" : "false"; s += ",";
  s += "\"previousActivity\":\""; s += recovery.stateName(); s += "\",";
  s += "\"previousOperationNumber\":"; s += recovery.operationNumber(); s += ",";
  s += "\"settings\":{";
  s += "\"lightThresholdPercent\":"; s += thresholdPercent; s += ",";
  s += "\"group1RunSeconds\":"; s += closeMs / 1000; s += ",";
  s += "\"group2RunSeconds\":"; s += openMs / 1000; s += ",";
  s += "\"groupShiftDelaySeconds\":"; s += shiftMs / 1000;
  s += "}}";
  return s;
}

String settingsJson() {
  return String("{\"lightThresholdPercent\":") + thresholdPercent +
    ",\"group1RunSeconds\":" + closeMs / 1000 +
    ",\"group2RunSeconds\":" + openMs / 1000 +
    ",\"groupShiftDelaySeconds\":" + shiftMs / 1000 + "}";
}

void sendJson(int code, const String& body) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json", body);
}

String bodyValue(const String& body, const char* key) {
  String marker = String("\"") + key + "\"";
  int p = body.indexOf(marker);
  if (p < 0) return "";
  p = body.indexOf(':', p + marker.length());
  if (p < 0) return "";
  ++p;
  while (p < (int)body.length() && (body[p] == ' ' || body[p] == '\"')) ++p;
  int e = p;
  while (e < (int)body.length() && body[e] >= '0' && body[e] <= '9') ++e;
  if (e == p) return "";
  return body.substring(p, e);
}

void handleStatus() { sendJson(200, stateJson()); }
void handleSettingsGet() { sendJson(200, settingsJson()); }

void handleSettingsPut() {
  String body = server.arg("plain");
  String v1 = bodyValue(body, "lightThresholdPercent");
  String v2 = bodyValue(body, "group1RunSeconds");
  String v3 = bodyValue(body, "group2RunSeconds");
  String v4 = bodyValue(body, "groupShiftDelaySeconds");
  if (v1.length() && v2.length() && v3.length() && v4.length()) {
    int t = v1.toInt(), c = v2.toInt(), o = v3.toInt(), d = v4.toInt();
    if (t <= 100 && c >= 1 && c <= 300 && o >= 1 && o <= 300 && d >= 1 && d <= 60) {
      thresholdPercent = t; closeMs = c * 1000UL; openMs = o * 1000UL; shiftMs = d * 1000UL;
      EEPROM.put(0, thresholdPercent); EEPROM.put(4, closeMs); EEPROM.put(8, openMs); EEPROM.put(12, shiftMs); EEPROM.commit();
    } else { sendJson(400, "{\"error\":\"Settings are outside allowed limits\"}"); return; }
  }
  sendJson(200, settingsJson());
}

void handleCommand() {
  String body = server.arg("plain");
  String command = bodyValue(body, "command");
  // bodyValue reads quoted command text too.
  if (command == "") {
    int p = body.indexOf("\"command\"");
    p = p < 0 ? -1 : body.indexOf(':', p);
    if (p >= 0) {
      p = body.indexOf('\"', p + 1);
      int e = p < 0 ? -1 : body.indexOf('\"', p + 1);
      if (p >= 0 && e > p) command = body.substring(p + 1, e);
    }
  }
  if (command == "STOP") {
    stopMotor(true); autoEnabled = false; manualMode = false; manualStep = 0; lastAutoAction = 0; lowLightStartedAt = 0;
    sendJson(200, String("{\"message\":\"Motor stopped\",\"state\":") + stateJson() + "}"); return;
  }
  if (recovery.needsDecision()) {
    if (command == "RECOVER_OPEN" || command == "RECOVER_CLOSE") {
      recovery.acknowledgeInterrupted();
      startGroup(command == "RECOVER_CLOSE" ? 1 : 2,
                 command == "RECOVER_CLOSE" ? closeMs : openMs);
      sendJson(200, String("{\"message\":\"Recovery decision accepted\",\"state\":") + stateJson() + "}"); return;
    }
    sendJson(409, "{\"error\":\"Previous movement was interrupted. Choose OPEN, CLOSE, or STOP first.\"}"); return;
  }
  if (command == "START") {
    if (!autoEnabled) { lastAutoAction = 0; lowLightStartedAt = 0; }
    autoEnabled = true; manualMode = false; manualStep = 0; lastCommand = "START";
    sendJson(200, String("{\"message\":\"Automatic control enabled\",\"state\":") + stateJson() + "}"); return;
  }
  if (command == "DEPEND") {
    autoEnabled = false;
    manualMode = true;
    if (activeGroup != 0) {
      const uint8_t stoppedGroup = activeGroup;
      stopMotor();
      manualStep = stoppedGroup == 1 ? 2 : 0;
    } else if (manualStep == 0) {
      startGroup(1, closeMs);
      if (activeGroup == 1) manualStep = 1;
    } else if (manualStep == 2) {
      startGroup(2, openMs);
      if (activeGroup == 2) manualStep = 3;
    }
    sendJson(200, String("{\"message\":\"Manual sequence updated\",\"state\":") + stateJson() + "}"); return;
  }
  sendJson(400, "{\"error\":\"Unknown command\"}");
}

void serveDashboard() {
  String path = server.uri();
  if (path == "/") path = "/index.html";
  if (!LittleFS.exists(path)) { server.send(404, "text/plain", "Dashboard files not found. Upload the frontend dist folder to LittleFS."); return; }
  File file = LittleFS.open(path, "r");
  String type = "text/plain";
  if (path.endsWith(".html")) type = "text/html";
  else if (path.endsWith(".css")) type = "text/css";
  else if (path.endsWith(".js")) type = "application/javascript";
  else if (path.endsWith(".svg")) type = "image/svg+xml";
  else if (path.endsWith(".ico")) type = "image/x-icon";
  else if (path.endsWith(".woff2")) type = "font/woff2";
  server.streamFile(file, type);
  file.close();
}

void setupRoutes() {
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/settings", HTTP_GET, handleSettingsGet);
  server.on("/api/settings", HTTP_PUT, handleSettingsPut);
  server.on("/api/command", HTTP_POST, handleCommand);
  server.onNotFound(serveDashboard);
  server.begin();
}

void sampleSensor() {
  if (millis() - lastSensorAt < 200) return;
  lastSensorAt = millis();
  ldrRaw = analogRead(LDR_PIN);
  const bool wasFault = sensorFault;
  sensorFault = ldrRaw <= 5 || ldrRaw >= 1018;
  brightness = constrain(map((long)ldrRaw, 1023L, 0L, 0L, 100L), 0L, 100L);
  if (sensorFault) {
    sensorValidated = false;
    sensorSamples = 0;
    sensorValidationStartedAt = 0;
  } else if (!sensorValidated) {
    if (sensorSamples == 0) sensorValidationStartedAt = millis();
    if (sensorSamples < 5) ++sensorSamples;
    if (sensorSamples >= 5 && millis() - sensorValidationStartedAt >= 1000) sensorValidated = true;
  }
  if (sensorFault && !wasFault && activeGroup != 0) {
    stopMotor();
    lastError = "LDR sensor fault: motor stopped and relays switched OFF";
  }
}

void serviceMotor() {
  if (activeGroup && millis() - motorStartedAt >= motorDuration) {
    uint8_t finished = activeGroup;
    allRelaysOff();
    if (finished == 1) recovery.completeClose();
    else recovery.completeOpen();
    if (manualMode) manualStep = finished == 1 ? 2 : 0;
    lastCommand = finished == 1 ? "CLOSE_COMPLETED" : "OPEN_COMPLETED";
  }
}

void servicePhysicalButtons() {
  bool a = digitalRead(AUTO_BUTTON);
  bool d = digitalRead(DEPEND_BUTTON);
  if (recovery.needsDecision()) {
    // Physical controls cannot bypass the recovery confirmation.
    previousAutoButton = a; previousDependButton = d; return;
  }
  if (a == LOW && previousAutoButton == HIGH && millis() - debounceAutoAt > 40) {
    debounceAutoAt = millis(); autoEnabled = !autoEnabled; manualMode = false;
    manualStep = 0; lastAutoAction = 0; lowLightStartedAt = 0;
    if (!autoEnabled) stopMotor();
  }
  if (d == LOW && previousDependButton == HIGH && millis() - debounceDependAt > 40) {
    debounceDependAt = millis();
    if (!autoEnabled) {
      manualMode = true;
      if (activeGroup) {
        const uint8_t stoppedGroup = activeGroup;
        stopMotor();
        manualStep = stoppedGroup == 1 ? 2 : 0;
      } else if (manualStep == 0) {
        startGroup(1, closeMs);
        if (activeGroup == 1) manualStep = 1;
      } else if (manualStep == 2) {
        startGroup(2, openMs);
        if (activeGroup == 2) manualStep = 3;
      }
    }
  }
  previousAutoButton = a; previousDependButton = d;
}

void serviceAutomatic() {
  if (!autoEnabled || recovery.needsDecision() || sensorFault || !sensorValidated) return;

  if (brightness >= thresholdPercent) {
    lowLightStartedAt = 0;
    if (lastAutoAction != 1 && activeGroup == 0) {
      startGroup(1, closeMs);
      if (activeGroup == 1) lastAutoAction = 1;
    }
    return;
  }

  // Confirm low light for the configured close travel time before opening.
  if (lowLightStartedAt == 0) lowLightStartedAt = millis();
  if (millis() - lowLightStartedAt < closeMs) return;
  if (lastAutoAction != 2 && activeGroup == 0) {
    startGroup(2, openMs);
    if (activeGroup == 2) lastAutoAction = 2;
  }
}

void setup() {
  // Set output latch OFF before changing pins to OUTPUT.
  for (uint8_t pin : CLOSE_PINS) { digitalWrite(pin, RELAY_OFF); pinMode(pin, OUTPUT); }
  for (uint8_t pin : OPEN_PINS)  { digitalWrite(pin, RELAY_OFF); pinMode(pin, OUTPUT); }
  pinMode(AUTO_BUTTON, INPUT_PULLUP);
  pinMode(DEPEND_BUTTON, INPUT_PULLUP);

  EEPROM.begin(EEPROM_BYTES);
  recovery.begin();
  uint8_t storedThreshold = 0; uint32_t storedClose = 0, storedOpen = 0, storedShift = 0;
  EEPROM.get(0, storedThreshold); EEPROM.get(4, storedClose); EEPROM.get(8, storedOpen); EEPROM.get(12, storedShift);
  if (storedThreshold <= 100 && storedClose >= 1000 && storedClose <= 300000 && storedOpen >= 1000 && storedOpen <= 300000 && storedShift >= 1000 && storedShift <= 60000) {
    thresholdPercent = storedThreshold; closeMs = storedClose; openMs = storedOpen; shiftMs = storedShift;
  }
  allRelaysOff();
  LittleFS.begin();
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASSWORD);
  setupRoutes();
}

void loop() {
  server.handleClient();
  sampleSensor();
  serviceMotor();
  servicePhysicalButtons();
  serviceAutomatic();
  yield();
}
