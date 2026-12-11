#include <Arduino.h>

#if defined(ESP32)
  #include "soc/soc.h"
  #include "soc/rtc_cntl_reg.h"
  #include <WiFi.h>
  #include <ESPmDNS.h>
  #include <AsyncTCP.h>
  #include <Update.h>
#elif defined(ESP8266)
  #include <ESP8266WiFi.h>
  #include <ESP8266mDNS.h>
  #include <ESPAsyncTCP.h>
  #include <Updater.h>
#endif

#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <PubSubClient.h>
#include <LittleFS.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#include "config.h"
#include "buzzer.h"
#include "profile.h"
#include "web_index_gz.h"

#if defined(DISPLAY_ST7789) && defined(ESP32)
  #include "display_st7789.h"
#elif defined(DISPLAY_NOKIA5110) && defined(ESP32)
  #include "display_nokia5110.h"
#elif defined(DISPLAY_SSD1306)
  Adafruit_SSD1306 display(128, 64, &Wire, -1);
#endif

// ================= ДРАЙВЕР РАСШИРИТЕЛЯ PCF8574 =================
uint8_t pcf_address = 0;
bool pcf_found = false;
uint8_t pcf_output_byte = 0x00;
bool fan_manual = false;
bool fan_active = false;

bool i2cPresent(uint8_t a);

void pcfWritePin(uint8_t pin, bool state) {
  if (!pcf_found) return;
  if (state) pcf_output_byte |= (1 << pin);
  else pcf_output_byte &= ~(1 << pin);

  pcf_output_byte |= (1 << PCF_PIN_BTN_BACK) | (1 << PCF_PIN_BTN_CONF);

  Wire.beginTransmission(pcf_address);
  Wire.write(pcf_output_byte);
  Wire.endTransmission();
}

uint8_t pcfReadByte() {
  if (!pcf_found) return 0xFF;
  Wire.requestFrom(pcf_address, (uint8_t)1);
  if (Wire.available()) {
    return Wire.read();
  }
  return 0xFF;
}

bool initPCF8574() {
  uint8_t addrs[] = {PCF8574_ADDR_1, PCF8574_ADDR_2, PCF8574A_ADDR};
  for (uint8_t a : addrs) {
    if (i2cPresent(a)) {
      pcf_address = a;
      pcf_found = true;
      pcf_output_byte = (1 << PCF_PIN_BTN_BACK) | (1 << PCF_PIN_BTN_CONF);
      Wire.beginTransmission(pcf_address);
      Wire.write(pcf_output_byte);
      Wire.endTransmission();
      return true;
    }
  }
  return false;
}

// ================= ОБЪЕКТЫ И ПЕРЕМЕННЫЕ =================
BuzzerEngine buzzer;
ProfileEngine profile;

uint32_t last_activity_time = 0;
uint32_t standby_timeout_min = 10;
StandbyMode standby_state = STBY_ACTIVE;
float pre_standby_target = 150.0f;
bool oled_sleeping = false;

TuneState tune_state = TUNE_OFF;
uint8_t   tune_cycles = 0;
uint32_t  tune_t1 = 0, tune_t2 = 0;
float     tune_t_low = 0, tune_t_high = 0;
bool      tune_relay_high = false;
float     tune_target = 150.0f;

float    session_wh = 0.0f;
uint32_t session_heat_sec = 0;
uint32_t lifetime_heat_min = 0;
uint32_t reflow_cycles_count = 0;
uint32_t last_energy_calc = 0;

//Adafruit_SSD1306 display(128, 64, &Wire, -1);
AsyncWebServer server(80);
AsyncWebSocket ws("/ws");
WiFiClient espClient;
PubSubClient mqttClient(espClient);

char wifi_ssid[33] = "", wifi_pass[65] = "", web_pin[33] = "";
char mqtt_server[64] = "192.168.1.100", mqtt_user[32] = "", mqtt_pass[32] = "";
char mqtt_topic[64] = "home/reflow_plate";
int  mqtt_port = 1883;
bool mqtt_enabled = false;
uint8_t cfg_sensor = CFG_AUTO;

float Kp = 5.0f, Ki = 0.05f, Kd = 20.0f;

uint8_t sensor = SN_SIM;
uint8_t sensor_st = SS_OK;
uint8_t fault = F_NONE;
bool    temp_valid = false, filter_init = false;
float   temp_f = 0, temp_prev = 0, rate_f = 0;
float   target_temp = 150.0f;
bool    is_heating = false, ssr_on = false;
float   PID_P = 0, PID_I = 0, PID_D = 0, output_power = 0;
uint32_t heat_start = 0, window_start = 0, last_tick = 0;
bool    nr_active = false; uint32_t nr_start = 0; float nr_temp = 0;
float   sim_T = SIM_AMB, sim_S = SIM_AMB;

bool    oled_ok = false;
uint32_t oled_probe = 0;
volatile int enc_delta = 0;

bool cfg_save = false, apply_sensor = false, mqtt_reconf = true, forceTele = true;
uint32_t restart_at = 0;
bool wifi_scan_running = false;

void drawOled();
void triggerAsyncWifiScan(); // Объявляем функцию для консоли

void IRAM_ATTR isrEncoder() {
  static uint32_t last = 0;
  uint32_t t = micros();
  if (t - last < 3000) return;
  last = t;
  if (digitalRead(PIN_ENC_DT)) enc_delta = enc_delta + 1; else enc_delta = enc_delta - 1;
}

void resetActivityTimer() {
  last_activity_time = millis();
  if (oled_sleeping && oled_ok) {
#if defined(DISPLAY_ST7789) && defined(ESP32)
    tft.enableSleep(false);
    tft.enableDisplay(true);
#elif defined(DISPLAY_NOKIA5110) && defined(ESP32)
    // Nokia 5110 просыпается при первой же перерисовке кадра
#elif defined(DISPLAY_SSD1306)
    display.ssd1306_command(SSD1306_DISPLAYON);
#endif
    oled_sleeping = false;
    drawOled();
    forceTele = true;
  }
  if (standby_state == STBY_STANDBY) {
    standby_state = STBY_ACTIVE;
    target_temp = pre_standby_target;
    buzzer.play(SND_CLICK);
    forceTele = true;
  }
}

// ================= ФАЙЛ PROFILES.JSON =================
// Убираем из текста символы, ломающие JSON и HTML: " ' \ < > & и управляющие
static void cleanText(char* s) {
  char* w = s;
  for (char* r = s; *r; r++) {
    unsigned char c = (unsigned char)*r;
    if (c < 0x20 || c == '"' || c == '\'' || c == '\\' || c == '<' || c == '>' || c == '&') continue;
    *w++ = *r;
  }
  *w = 0;
}
void createDefaultProfiles() {
  File f = LittleFS.open("/profiles.json", "w");
  if (!f) return;
  const char* def_json = "["
    "{\"id\":0,\"name\":\"Sn63\",\"desc\":\"Leaded Sn63Pb37\",\"pre\":150,\"soak\":165,\"soak_t\":60,\"ref\":215,\"ref_t\":25},"
    "{\"id\":1,\"name\":\"LeadFree\",\"desc\":\"Lead-Free SAC305\",\"pre\":160,\"soak\":180,\"soak_t\":75,\"ref\":235,\"ref_t\":30},"
    "{\"id\":2,\"name\":\"Bi58_Low\",\"desc\":\"Low-temp Sn42Bi58\",\"pre\":100,\"soak\":120,\"soak_t\":45,\"ref\":165,\"ref_t\":20},"
    "{\"id\":3,\"name\":\"LED_Alu\",\"desc\":\"Alu LED Strip\",\"pre\":120,\"soak\":140,\"soak_t\":30,\"ref\":190,\"ref_t\":25}"
  "]";
  f.print(def_json);
  f.close();
  Serial.println(F("[FS] Created default /profiles.json"));
}

void loadProfiles() {
#if defined(ESP32)
  LittleFS.begin(true);
#else
  LittleFS.begin();
#endif
  if (!LittleFS.exists("/profiles.json")) {
    createDefaultProfiles();
  }
  File f = LittleFS.open("/profiles.json", "r");
  if (!f) return;
  DynamicJsonDocument doc(1024);
  DeserializationError err = deserializeJson(doc, f);
  f.close();

  if (err) {
    Serial.println(F("[FS] profiles.json corrupted, recreating defaults..."));
    createDefaultProfiles();
    return;
  }

  JsonArray arr = doc.as<JsonArray>();
  for (size_t i = 0; i < 4 && i < arr.size(); i++) {
    JsonObject obj = arr[i];
    strlcpy(profile.list[i].name, obj["name"] | "Prof", sizeof(profile.list[i].name));
    strlcpy(profile.list[i].desc, obj["desc"] | "", sizeof(profile.list[i].desc));
    profile.list[i].preheat  = obj["pre"] | 150.0f;
    profile.list[i].soak     = obj["soak"] | 165.0f;
    profile.list[i].soak_t   = obj["soak_t"] | 60;
    profile.list[i].reflow   = obj["ref"] | 215.0f;
    profile.list[i].reflow_t = obj["ref_t"] | 25;
    cleanText(profile.list[i].name);                    // имена из файла тоже чистим
    cleanText(profile.list[i].desc);
    if (!profile.list[i].name[0]) strlcpy(profile.list[i].name, "Prof", sizeof(profile.list[i].name));
  }
  Serial.println(F("[FS] 4 Profiles loaded from /profiles.json"));
}

void saveProfiles() {
  File f = LittleFS.open("/profiles.json", "w");
  if (!f) return;
  DynamicJsonDocument doc(1024);
  JsonArray arr = doc.to<JsonArray>();
  for (uint8_t i = 0; i < 4; i++) {
    JsonObject obj = arr.createNestedObject();
    obj["id"]     = i;
    obj["name"]   = profile.list[i].name;
    obj["desc"]   = profile.list[i].desc;
    obj["pre"]    = (int)profile.list[i].preheat;
    obj["soak"]   = (int)profile.list[i].soak;
    obj["soak_t"] = profile.list[i].soak_t;
    obj["ref"]    = (int)profile.list[i].reflow;
    obj["ref_t"]  = profile.list[i].reflow_t;
  }
  serializeJson(doc, f);
  f.close();
  Serial.println(F("[FS] Profiles saved to LittleFS"));
}

void loadConfig() {
#if defined(ESP32)
  if (!LittleFS.begin(true)) return;
#else
  if (!LittleFS.begin()) return;
#endif
  if (!LittleFS.exists("/config.json")) return; // Предотвращаем лишнее предупреждение в логе
  File f = LittleFS.open("/config.json", "r");
  if (!f) return;
  DynamicJsonDocument d(1536);
  if (!deserializeJson(d, f)) {
    strlcpy(wifi_ssid,   d["wifi_ssid"] | "", sizeof(wifi_ssid));
    strlcpy(wifi_pass,   d["wifi_pass"] | "", sizeof(wifi_pass));
    strlcpy(web_pin,     d["pin"] | "", sizeof(web_pin));
    strlcpy(mqtt_server, d["server"] | "192.168.1.100", sizeof(mqtt_server));
    strlcpy(mqtt_user,   d["user"] | "", sizeof(mqtt_user));
    strlcpy(mqtt_pass,   d["pass"] | "", sizeof(mqtt_pass));
    strlcpy(mqtt_topic,  d["topic"] | "home/reflow_plate", sizeof(mqtt_topic));
    mqtt_port    = d["port"] | 1883;
    mqtt_enabled = d["enabled"] | false;
    buzzer.mute  = d["mute"] | false;
    standby_timeout_min = d["stby_m"] | 10;
    lifetime_heat_min   = d["tot_m"] | 0;
    reflow_cycles_count = d["r_cyc"] | 0;
    cfg_sensor   = d["sensor"] | 0;
    if (cfg_sensor > CFG_SIM) cfg_sensor = CFG_AUTO;
    Kp = d["kp"] | Kp; Ki = d["ki"] | Ki; Kd = d["kd"] | Kd;
  }
  f.close();
}

void saveConfig() {
  File f = LittleFS.open("/config.json", "w");
  if (!f) return;
  DynamicJsonDocument d(1536);
  d["wifi_ssid"] = wifi_ssid; d["wifi_pass"] = wifi_pass; d["pin"] = web_pin;
  d["server"] = mqtt_server; d["port"] = mqtt_port; d["user"] = mqtt_user;
  d["pass"] = mqtt_pass; d["topic"] = mqtt_topic; d["enabled"] = mqtt_enabled;
  d["sensor"] = cfg_sensor; d["kp"] = Kp; d["ki"] = Ki; d["kd"] = Kd;
  d["mute"] = buzzer.mute;
  d["stby_m"] = standby_timeout_min;
  d["tot_m"]  = lifetime_heat_min;
  d["r_cyc"]  = reflow_cycles_count;
  serializeJson(d, f);
  f.close();
}

void setSecret(char* dst, size_t n, const char* in) {
  if (!in || !in[0]) return;
  if (strcmp(in, "-") == 0) dst[0] = 0; else strlcpy(dst, in, n);
}

// ================= ДАТЧИКИ =================
uint16_t maxRaw() {
  digitalWrite(PIN_MAX_CS, LOW);
  delayMicroseconds(10);
  uint16_t v = 0;
  for (int i = 0; i < 16; i++) {
    digitalWrite(PIN_MAX_SCK, LOW);
    delayMicroseconds(5);
    v = (v << 1) | (digitalRead(PIN_MAX_SO) ? 1 : 0);
    digitalWrite(PIN_MAX_SCK, HIGH);
    delayMicroseconds(5);
  }
  digitalWrite(PIN_MAX_CS, HIGH);
  return v;
}

uint8_t readMax(float &t) {
  uint16_t v = maxRaw();
  if (v == 0x0000 || (v & 0x8002)) return SS_ABSENT;
  if (v & 0x0004) return SS_OPEN;
  t = (v >> 3) * 0.25f;
  return SS_OK;
}

uint8_t readNtc(float &t) {
  uint32_t sum = 0;
  for (int i = 0; i < 8; i++) {
    sum += analogRead(PIN_NTC_ADC);
    delay(2);
  }
  float avg = sum / 8.0f;

   // Проверка короткого замыкания термистора на землю (0 Ом)
#if defined(ESP32)
  if (avg < 15.0f) return SS_OPEN;
  // Насыщение АЦП ESP32 при R_fixed=4.7k (холодный стол <= 32°C) не отличить от обрыва NTC.
  // Пока нагрев не идёт, считаем «холодным» (25°C). Если насыщение держится 45 с ВО ВРЕМЯ нагрева, это обрыв.
  static uint32_t sat_since = 0;
  if (avg >= 4080.0f) {
    if (!is_heating) sat_since = 0;                          // таймер идёт только во время нагрева
    else if (!sat_since) sat_since = millis();
    if (sat_since && millis() - sat_since > 45000UL) return SS_OPEN;
    t = 25.0f;
    return SS_OK;
  }
  sat_since = 0;
#else
  // На ESP8266 с калиброванным ADC_FULL_V=3.2V шкала честная до 1023:
  if (avg < 5.0f || avg > 1020.0f) return SS_OPEN;
#endif

  // Расчет отношения напряжений: 12 бит для ESP32 (4095) и 10 бит для ESP8266 (1023)
#if defined(ESP32)
  float ratio = (avg / 4095.0f) * (ADC_FULL_V / NTC_VCC);
#else
  float ratio = (avg / 1023.0f) * (ADC_FULL_V / NTC_VCC);
#endif

  if (ratio <= 0.0f) ratio = 0.0001f;
  if (ratio >= 1.0f) ratio = 0.9999f;

  // Расчет сопротивления терморезистора: [VCC] --- [Resistor] --- (Pin) --- [NTC] --- [GND]
  float r = NTC_R_FIXED * (ratio / (1.0f - ratio));

  // Формула Стейнхарта-Харта (Beta)
  float inv = logf(r / NTC_R0) / NTC_BETA + 1.0f / (25.0f + 273.15f);
  t = 1.0f / inv - 273.15f;

  // Проверка диапазона температур для столика (от 0 до 300 °C)
  if (t < 0.0f || t > 300.0f) {
    return SS_RANGE;
  }

  return SS_OK;
}
//==================================================
bool maxPresent() {
  int found = 0;
  delay(300);
  for (int i = 0; i < 3; i++) {
    float t;
    if (readMax(t) != SS_ABSENT) found++;
    delay(260);
  }
  return found == 3;
}

void simStep(float dt) {
  float p = (is_heating && fault == F_NONE) ? SIM_PMAX * output_power / 100.0f : 0.0f;
  sim_T += (p - SIM_K * (sim_T - SIM_AMB)) / SIM_C * dt;
  sim_S += (sim_T - sim_S) * (1.0f - expf(-dt / SIM_TAU_S));
}
float simReading() {
  float v = sim_S + random(-100, 101) / 400.0f;
  return roundf(v * 4.0f) / 4.0f;
}

static inline bool okf(float v) { return !isnan(v) && fabsf(v) < 1e30f; }
float limitTemp() { return sensor == SN_NTC ? LIMIT_NTC : LIMIT_TC; }

void setTarget(float v) {
  if (!okf(v)) return;
  float mx = limitTemp() - TARGET_MARGIN;
  v = roundf(v);
  target_temp = v < 0 ? 0 : (v > mx ? mx : v);
}

void pidReset() { PID_I = 0; PID_P = 0; PID_D = 0; rate_f = 0; temp_prev = temp_f; nr_active = false; }

void stopHeating() { 
  is_heating = false; 
  output_power = 0; 
  digitalWrite(PIN_SSR, LOW); // Физически гарантированно гасим реле!
  ssr_on = false;
  profile.stop();
  if (tune_state != TUNE_DONE) tune_state = TUNE_OFF;
  pidReset(); 
}

// ================= АВТОТЮН С ИСПРАВЛЕННОЙ МАТЕМАТИКОЙ =================
void startAutoTune() {
  if (fault != F_NONE || !temp_valid) return;
  stopHeating();
  tune_target = 150.0f;
  float tune_cap = limitTemp() - 2 * TARGET_MARGIN;   // для NTC потолок ниже, иначе цель 150°C недостижима
  if (tune_target > tune_cap) tune_target = tune_cap;
  setTarget(tune_target);
  tune_state = TUNE_RUNNING;
  tune_cycles = 0;
  tune_t_low = 500.0f;
  tune_t_high = 0.0f;
  tune_relay_high = true;
  tune_t1 = millis();
  heat_start = millis(); 
  is_heating = true;
  output_power = 100.0f;
  strlcpy(profile.name, "Tune", sizeof(profile.name));
  buzzer.play(SND_REFLOW_START);
  forceTele = true;
}

void runAutoTune(uint32_t now) {
  if (tune_state != TUNE_RUNNING) return;

  if (temp_f > tune_t_high) tune_t_high = temp_f;
  if (temp_f < tune_t_low)  tune_t_low  = temp_f;

  if (tune_relay_high && temp_f >= tune_target) {
    tune_relay_high = false;
    output_power = 0.0f;
  } 
  else if (!tune_relay_high && temp_f <= tune_target) {
    tune_relay_high = true;
    output_power = 100.0f;
    tune_cycles++;

    if (tune_cycles == 1) {
      tune_t1 = now;
      tune_t_high = temp_f;
      tune_t_low = temp_f;
    } 
    else if (tune_cycles >= 4) {
      tune_t2 = now;
      float pu = ((tune_t2 - tune_t1) / 3000.0f);
      float a  = (tune_t_high - tune_t_low) / 2.0f;
      if (a < 0.5f) a = 0.5f;

      // ИСПРАВЛЕНИЕ: d = 50% амплитуды реле, числитель 200 вместо 400!
      float ku = (4.0f * 50.0f) / (3.14159265f * a);
      // Осторожное правило вместо классического Циглера-Никольса (проверено на 4 моделях плиты: перелёт <= 2.2°C,
      // классика давала +5...+9°C): Kp = 0.125*Ku, Ti = 2.8*Pu, Td = 0.35*Pu
      Kp = 0.125f * ku;
      Ki = Kp / (2.8f * pu);
      Kd = Kp * (0.35f * pu);

      Kp = constrain(Kp, 0.5f, 50.0f);
      Ki = constrain(Ki, 0.001f, 1.0f);
      Kd = constrain(Kd, 1.0f, 200.0f);

      tune_state = TUNE_DONE;
      is_heating = false;
      output_power = 0.0f;
      pidReset();
      cfg_save = true;
      buzzer.play(SND_COMPLETE);
      forceTele = true;
    }
  }
}

void tripFault(uint8_t f) {
  if (fault == F_NONE) {
    fault = f;
    buzzer.play(SND_FAULT);
  }
  stopHeating();
  forceTele = true;
}

bool startHeating() {
  if (fault != F_NONE || !temp_valid) return false;
  pidReset();
  is_heating = true;
  standby_state = STBY_ACTIVE; 
  heat_start = millis();
  resetActivityTimer();        
  buzzer.play(SND_CLICK);
  return true;
}

void applySensor() {
  switch (cfg_sensor) {
    case CFG_MAX: sensor = SN_MAX; break;
    case CFG_NTC: sensor = SN_NTC; break;
    case CFG_SIM: sensor = SN_SIM; break;
    default:
      if (maxPresent()) {
        sensor = SN_MAX;
      } else {
        float dummy = 0;
        sensor = (readNtc(dummy) == SS_OK) ? SN_NTC : SN_SIM;
      }
      break;
  }
  filter_init = false; temp_valid = false;
  sim_T = sim_S = SIM_AMB;
  setTarget(target_temp);
  Serial.printf("Sensor: %s\n", SENSOR_NAMES[sensor]);
}

// --- Кроссплатформенное управление вентилятором (ШИМ для ESP32, Реле для ESP8266) ---
uint8_t fan_speed_val = 0;

void setFanSpeed(uint8_t pct) {
  pct = constrain(pct, 0, 100);
  fan_speed_val = pct;
  fan_active = (pct > 0);
#if defined(ESP32)
  // На ESP32: маппим 1..100% в скважность 8-битного ШИМ (70..255), чтобы мотор гарантированно стартовал
  uint32_t duty = (pct == 0) ? 0 : map(pct, 1, 100, 75, 255);
  ledcWrite(2, duty); // Канал LEDC 2
#else
  // На ESP8266: релейное переключение через расширитель PCF8574
  if (pcf_found) pcfWritePin(PCF_PIN_FAN, pct > 0);
#endif
}

void controlTick(uint32_t now) {
  float dt = (now - last_tick) / 1000.0f;
  last_tick = now;
  if (dt <= 0 || dt > 5) dt = SAMPLE_MS / 1000.0f;

  static uint32_t probe_t = 0; static uint8_t hits = 0;
  if (cfg_sensor == CFG_AUTO && sensor == SN_SIM && !is_heating && now - probe_t > 3000) {
    probe_t = now;
    float tt;
    if (readMax(tt) != SS_ABSENT) { if (++hits >= 3) { sensor = SN_MAX; filter_init = false; hits = 0; } }
    else hits = 0;
  }

  float raw = 0; uint8_t st = SS_OK;
  if (sensor == SN_SIM)      { simStep(dt); raw = simReading(); }
  else if (sensor == SN_MAX) st = readMax(raw);
  else                       st = readNtc(raw);

  sensor_st = st;
  temp_valid = (st == SS_OK);

  if (!temp_valid) {
    filter_init = false;
    output_power = 0;
    if (is_heating) tripFault(st == SS_ABSENT ? F_NO_SENSOR : (st == SS_OPEN ? F_SENSOR_OPEN : F_SENSOR_RANGE));
    return;
  }

  if (!filter_init) { temp_f = raw; temp_prev = raw; rate_f = 0; filter_init = true; }
  else { temp_prev = temp_f; temp_f += 0.35f * (raw - temp_f); }

  // ИСПРАВЛЕНИЕ: Защиты работают ВСЕГДА, в том числе при автотюне!
  if (raw > limitTemp()) tripFault(F_OVERTEMP);
  if (is_heating && now - heat_start > HEAT_MAX_MS) tripFault(F_TIMEOUT);

  // Контроль срыва нагрева (NO HEATING) — теперь работает и при автотюне
  if (output_power >= 90.0f && is_heating) {
    if (!nr_active) { nr_active = true; nr_start = now; nr_temp = temp_f; }
    else if (temp_f - nr_temp >= NO_RISE_DT) { nr_start = now; nr_temp = temp_f; }
    else if (now - nr_start > NO_RISE_MS) tripFault(F_NO_RISE);
  } else {
    nr_active = false;
  }

  if (tune_state == TUNE_RUNNING) {
    runAutoTune(now);
    return;
  }

  uint8_t auto_fan_speed = 0;
  ReflowPhase prev_phase = profile.current_phase;
  profile.tick(now, temp_f, target_temp, is_heating, auto_fan_speed);

  // Если за 90 сек не вышли на пик — выбиваем аппаратную аварию таймаута
  if (profile.timed_out) {
    profile.timed_out = false;
    tripFault(F_TIMEOUT);
  }

  if (prev_phase == PHASE_REFLOW && profile.current_phase == PHASE_COOLDOWN && fault == F_NONE) {
    reflow_cycles_count++;
    cfg_save = true;
  }

  // При ручном включении дуем на 100%, при профиле — по кривой JEDEC
  uint8_t target_fan_speed = fan_manual ? 100 : auto_fan_speed;
  setFanSpeed(target_fan_speed);


  //Standby не поднимает уставку, если она уже ниже STANDBY_TEMP
  if (is_heating && !profile.is_active && standby_timeout_min > 0) {
    uint32_t idle_ms = now - last_activity_time;
    uint32_t t_standby = standby_timeout_min * 60UL * 1000UL;
    uint32_t t_off     = t_standby + (15UL * 60UL * 1000UL);

    if (standby_state == STBY_ACTIVE && idle_ms >= t_standby) {
      standby_state = STBY_STANDBY;
      pre_standby_target = target_temp;
      target_temp = (target_temp > STANDBY_TEMP) ? STANDBY_TEMP : max(40.0f, target_temp - 20.0f);
      buzzer.play(SND_REFLOW_START);
      forceTele = true;
    } else if (standby_state == STBY_STANDBY && idle_ms >= t_off) {
      standby_state = STBY_SLEEP_OFF;
      stopHeating();
      buzzer.play(SND_COMPLETE);
      forceTele = true;
    }
  }

  if (is_heating) {
    float e = target_temp - temp_f;
    rate_f += 0.3f * ((temp_f - temp_prev) / dt - rate_f);
    PID_P = Kp * e;
    if (fabsf(e) < I_ZONE) { PID_I += Ki * e * dt; if (PID_I < 0) PID_I = 0; if (PID_I > 100) PID_I = 100; }
    else if (e < 0) PID_I = 0;
    PID_D = -Kd * rate_f;
    float u = PID_P + PID_I + PID_D;
    output_power = u < 0 ? 0 : (u > 100 ? 100 : u);
  } else {
    output_power = 0; PID_P = 0; PID_D = 0;
  }
}

void updateSSR(uint32_t now) {
  if (now - window_start >= WINDOW_MS) window_start = now;
  bool on = is_heating && fault == F_NONE && temp_valid &&
            (output_power * WINDOW_MS / 100.0f > (float)(now - window_start));
  ssr_on = on;
  digitalWrite(PIN_SSR, (on && sensor != SN_SIM) ? HIGH : LOW);
}

#include "menu.h"   // меню энкодера, заставка и экран OTA (использует глобальные переменные и функции выше)
void pollInputs(uint32_t now) {
  static uint8_t preset_cycle = 0; // Доступна и кнопке Confirm, и кнопке энкодера

  // --- 1. ВРАЩЕНИЕ ЭНКОДЕРА ---
  noInterrupts(); int d = enc_delta; enc_delta = 0; interrupts();
  if (d) { 
    resetActivityTimer();
    if (menuActive()) {
      menuTurn(d); // Навигация внутри открытого меню
    } else {
      if (profile.is_active) stopHeating();
      setTarget(target_temp + d * 5); 
      strlcpy(profile.name, "Manual", sizeof(profile.name));
      buzzer.play(SND_CLICK);
    }
    forceTele = true; 
  }

  // --- 2. КНОПКА ЭНКОДЕРА: СРАБАТЫВАНИЕ СТРОГО НА НАЖАТИЕ ВНИЗ (DOWN-PRESS) ---
  static bool last_sw = HIGH, stable_sw = HIGH; 
  static uint32_t t_sw = 0;

  bool r_sw = digitalRead(PIN_ENC_SW);
  if (r_sw != last_sw) { last_sw = r_sw; t_sw = now; }
  if (now - t_sw > 40 && r_sw != stable_sw) {
    stable_sw = r_sw;
    if (stable_sw == LOW) { // Срабатывание сразу в момент нажатия!
      resetActivityTimer();
      buzzer.play(SND_CLICK);

      if (fault != F_NONE) {
        fault = F_NONE; // Мгновенный сброс аварии
      } else if (is_heating || profile.is_active) {
        stopHeating();  // Мгновенный стоп ТЭНа или активного профиля (включая фазу остывания)
      } else if (menuActive()) {
        menuPress();    // Выбор пункта меню (OK)
      } else {
        // Запуск выбранного пресета или ручного нагрева
        if (strcmp(profile.name, "Phone 80C") == 0) {
          profile.startHold("Phone 80C", 80.0f, 15);
        } else if (strcmp(profile.name, "PCB 110C") == 0) {
          profile.startHold("PCB 110C", 110.0f, 20);
        } else if (strcmp(profile.name, "Manual") != 0) {
          profile.startByIndex(preset_cycle);
        }
        startHeating();
      }
      forceTele = true;
    }
  }

  // --- 3. КРОССПЛАТФОРМЕННЫЙ ОПРОС КНОПОК BACK И CONFIRM ---
  static uint32_t btn_poll_timer = 0;
  static bool last_btn_back = HIGH, last_btn_conf = HIGH;

  // Переменные для отслеживания удержания кнопки CONFIRM
  static uint32_t conf_down_time = 0;
  static bool conf_long_fired = false;

  if (now - btn_poll_timer > 40) {
    btn_poll_timer = now;
    
    bool btn_back = HIGH;
    bool btn_conf = HIGH;

#if defined(ESP32)
    btn_back = digitalRead(PIN_BTN_BACK);
    btn_conf = digitalRead(PIN_BTN_CONF);
#else
    if (pcf_found) {
      uint8_t pcf_data = pcfReadByte();
      btn_back = (pcf_data & (1 << PCF_PIN_BTN_BACK)) ? HIGH : LOW;
      btn_conf = (pcf_data & (1 << PCF_PIN_BTN_CONF)) ? HIGH : LOW;
    }
#endif

    // ===== КНОПКА BACK: СРАБАТЫВАНИЕ СРАЗУ НА НАЖАТИЕ =====
    if (btn_back == LOW && last_btn_back == HIGH) {
      resetActivityTimer();
      buzzer.play(SND_CLICK);

      if (fault != F_NONE) {
        fault = F_NONE; // Мгновенный сброс аварии
      } else if (is_heating) {
        stopHeating();
        fan_manual = true; // Аварийный стоп ТЭНа + принудительный обдув кулером
      } else if (menuActive()) {
        menuBack(); // В меню: шаг назад
      } else {
        fan_manual = !fan_manual; // В простое: включение/выключение обдува
      }
      forceTele = true;
    }
    last_btn_back = btn_back;

    // ===== КНОПКА CONFIRM =====
    // 1) Фиксация момента нажатия вниз
    if (btn_conf == LOW && last_btn_conf == HIGH) {
      conf_down_time = now;
      conf_long_fired = false;
    }

    // 2) Удержание кнопки CONFIRM >= 1000 мс (Вход / Выход из меню)
    if (btn_conf == LOW && !conf_long_fired && (now - conf_down_time >= 1000)) {
      conf_long_fired = true;
      resetActivityTimer();
      if (!is_heating && fault == F_NONE) {
        if (!menuActive()) {
          if (menuCanOpen()) menuOpen(); // Вход в меню
        } else {
          menuClose(); // Выход из меню
        }
      } else {
        buzzer.play(SND_FAULT);
      }
      forceTele = true;
    }

    // 3) Отпускание кнопки CONFIRM (Короткий клик < 1000 мс)
    if (btn_conf == HIGH && last_btn_conf == LOW) {
      if (!conf_long_fired) {
        resetActivityTimer();
        if (menuActive()) {
          menuPress(); // Внутри меню: OK / Выбрать
          buzzer.play(SND_CLICK);
        } else if (is_heating || profile.is_active) {
          buzzer.play(SND_FAULT); // Во время нагрева: блокировка со звуком ошибки
        } else {
          buzzer.play(SND_CLICK);
          // В простое: переключение 6 пресетов по кругу
          preset_cycle = (preset_cycle + 1) % 6;
          if (preset_cycle < 4) {
            setTarget(profile.list[preset_cycle].preheat);
            strlcpy(profile.name, profile.list[preset_cycle].name, sizeof(profile.name));
          } else if (preset_cycle == 4) {
            setTarget(80.0f);
            strlcpy(profile.name, "Phone 80C", sizeof(profile.name));
          } else {
            setTarget(110.0f);
            strlcpy(profile.name, "PCB 110C", sizeof(profile.name));
          }
        }
        forceTele = true;
      }
    }
    last_btn_conf = btn_conf;
  }
}

bool i2cPresent(uint8_t a) { Wire.beginTransmission(a); return Wire.endTransmission() == 0; }

bool initOled() {
#if defined(DISPLAY_ST7789) && defined(ESP32)
  return initTFT();
#elif defined(DISPLAY_NOKIA5110) && defined(ESP32)
  return initNokia();
#elif defined(DISPLAY_SSD1306)
  // Проверяем физическое присутствие дисплея на шине I2C (0x3C или 0x3D)
  uint8_t addr = 0;
  if (i2cPresent(0x3C)) addr = 0x3C;
  else if (i2cPresent(0x3D)) addr = 0x3D;

  if (addr == 0) {
    Serial.println(F("[OLED] Display NOT detected at 0x3C or 0x3D!"));
    return false;
  }

  delay(100);

  if (!display.begin(SSD1306_SWITCHCAPVCC, addr)) {
    Serial.printf("[OLED] Allocation or I2C fail at 0x%02X!\n", addr);
    return false;
  }

  // Перезапуск помпы накачки питания матрицы (специфика SSD1306 / SSD1315)
  Wire.beginTransmission(addr);
  Wire.write(0x00);
  Wire.write(0x8D);
  Wire.write(0x14);
  Wire.write(0xAF);
  Wire.write(0x81);
  Wire.write(0xFF);
  Wire.endTransmission();

  delay(20);

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(2);
  display.setCursor(10, 24);
  display.print("REFLOW OK");
  display.display();

  Serial.printf("[OLED] SSD1306 successfully initialized at 0x%02X\n", addr);
  return true;
#else
  // Режим Headless (без дисплея)
  return false;
#endif
}

void drawOled() {
  if (!oled_ok || oled_sleeping) return;

#if defined(DISPLAY_ST7789) && defined(ESP32)
  if (ota_percent >= 0) { drawOtaST7789(ota_percent); return; }
  if (menuActive()) return; // Меню перерисовывается только в menuTick() по событию!
  drawUI_ST7789(temp_f, target_temp, output_power, is_heating, ssr_on, 
                fan_active, profile.name, PHASE_NAMES[profile.current_phase], 
                fault, buzzer.mute, oled_sleeping, temp_valid);
  return;
#elif defined(DISPLAY_NOKIA5110) && defined(ESP32)
  if (ota_percent >= 0) { drawOtaNokia(ota_percent); return; }
  if (menuActive()) return; // Меню перерисовывается только в menuTick() по событию!
  drawUI_Nokia(temp_f, target_temp, output_power, is_heating, ssr_on, 
               fan_active, profile.name, PHASE_NAMES[profile.current_phase], 
               fault, buzzer.mute, oled_sleeping, temp_valid);
  return;
#elif defined(DISPLAY_SSD1306)
  if (ota_percent >= 0) { drawOtaProgress(); return; }
  if (menuActive()) { menuDraw(); return; } // Меню на OLED SSD1306
  display.clearDisplay();

  display.setTextSize(1);
  display.setCursor(2, 2);
  if (WiFi.status() == WL_CONNECTED) display.print(WiFi.localIP());
  else { display.print("AP "); display.print(WiFi.softAPIP()); }
  
  if (buzzer.mute) {
    display.setCursor(110, 2);
    display.print("[M]");
  }

  display.drawFastHLine(0, 11, 128, SSD1306_WHITE);

  char status_str[36];
  if (fault != F_NONE) {
    snprintf(status_str, sizeof(status_str), "FAULT: %s", FAULT_NAMES[fault]);
  } else if (tune_state == TUNE_RUNNING) {
    snprintf(status_str, sizeof(status_str), "TUNE: Cyc %d/3", tune_cycles);
  } else if (standby_state == STBY_STANDBY) {
    snprintf(status_str, sizeof(status_str), "ZZZ [STANDBY]");
  } else {
    if (profile.is_active) snprintf(status_str, sizeof(status_str), "%s: %s", profile.name, PHASE_NAMES[profile.current_phase]);
    else snprintf(status_str, sizeof(status_str), "%s [%s]", is_heating ? "HEAT" : "IDLE", profile.name);
  }
  
  int16_t status_x = (128 - (strlen(status_str) * 6)) / 2;
  if (status_x < 0) status_x = 0;
  display.setCursor(status_x, 14);
  display.print(status_str);

  char temp_str[16];
  if (temp_valid) {
    snprintf(temp_str, sizeof(temp_str), "%.1f%cC", temp_f, (char)247);
  } else {
    snprintf(temp_str, sizeof(temp_str), "NO SENSOR");
  }

  display.setTextSize(2);
  int16_t temp_x = (128 - (strlen(temp_str) * 12)) / 2;
  if (temp_x < 0) temp_x = 0;
  display.setCursor(temp_x, 26);
  display.print(temp_str);

  display.drawFastHLine(0, 44, 128, SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(4, 46);
  display.printf("Set:%d%cC", (int)target_temp, (char)247);

  display.setCursor(76, 46);
  display.printf("Pwr:%d%%", (int)output_power);

  display.setCursor(4, 56);
  display.print(ssr_on ? "SSR: ON" : "SSR: off");

  if (fan_active) {
    display.setCursor(64, 56);
    display.print("[FAN]");
  }
  if (sensor == SN_SIM) {
    display.setCursor(96, 56);
    display.print("[SIM]");
  }

  display.display();
#endif
}

// ================= WEB SERIAL CONSOLE (TASMOTA STYLE) =================
bool web_console_enabled = false;

void consoleLog(const char* msg) {
  Serial.println(msg);
  if (web_console_enabled && ws.count() > 0) {
    DynamicJsonDocument doc(256);
    doc["type"] = "log";
    doc["msg"] = msg;
    String out;
    serializeJson(doc, out);
    ws.textAll(out);
  }
}
void consoleLog(const String& msg) { consoleLog(msg.c_str()); }

void handleConsoleCommand(const String& cmd_raw) {
  String cmd = cmd_raw;
  cmd.trim();
  cmd.toLowerCase();

  if (cmd == "help") {
    consoleLog("[CMD] Available: help, status, reboot, stop, fan on/off, mute on/off, preheat <temp> <min>, target <temp>, scan, i2cscan, oledtest, oledsh");
  } 
  else if (cmd.startsWith("preheat")) {
    // Формат: "preheat 80 15" или просто "preheat 80"
    int first_space = cmd.indexOf(' ');
    int second_space = cmd.indexOf(' ', first_space + 1);
    float t = 80.0f;
    uint32_t m = 15;
    if (first_space > 0) {
      if (second_space > 0) {
        t = cmd.substring(first_space + 1, second_space).toFloat();
        m = cmd.substring(second_space + 1).toInt();
      } else {
        t = cmd.substring(first_space + 1).toFloat();
      }
    }
    if (t >= 40.0f && t <= 150.0f && m >= 1 && m <= 120) {
      char p_name[24];
      snprintf(p_name, sizeof(p_name), "Hold %.0fC", t);
      profile.startHold(p_name, t, m);
      startHeating();
      consoleLog("[CMD] Preheater started: " + String((int)t) + " C for " + String((int)m) + " min.");
    } else {
      consoleLog("[ERR] Usage: preheat <temp 40-150> <minutes 1-120>");
    }
    forceTele = true;
  } 
  else if (cmd == "i2c" || cmd == "i2cscan") {
#if (defined(DISPLAY_ST7789) || defined(DISPLAY_NOKIA5110)) && defined(ESP32)
    consoleLog("[I2C] Disabled! GPIO21 & GPIO22 are exclusively used by SPI Display (DC/RST).");
#else
    consoleLog("[I2C] Scanning bus (SDA=GPIO" + String(PIN_I2C_SDA) + ", SCL=GPIO" + String(PIN_I2C_SCL) + ")...");
    uint8_t count = 0;
    for (uint8_t addr = 1; addr < 127; addr++) {
      Wire.beginTransmission(addr);
      if (Wire.endTransmission() == 0) {
        String dev = "Unknown Device";
        if (addr == 0x3C || addr == 0x3D) dev = "OLED Display (SSD1306/SH1106)";
        else if (addr >= 0x20 && addr <= 0x27) dev = "PCF8574 I/O Expander";
        else if (addr >= 0x38 && addr <= 0x3F) dev = "PCF8574A I/O Expander";
        else if (addr == 0x68) dev = "DS3231 RTC Clock";
        
        char b[64];
        snprintf(b, sizeof(b), " -> Found: 0x%02X [%s]", addr, dev.c_str());
        consoleLog(b);
        count++;
      }
    }
    consoleLog("[I2C] Scan complete. Total devices: " + String(count));
#endif
  }
  else if (cmd == "oledtest") {
#if defined(DISPLAY_SSD1306)
    consoleLog("[OLED] Running hardware fill test (White screen, Contrast 255)...");
    display.ssd1306_command(SSD1306_DISPLAYON);
    display.ssd1306_command(SSD1306_SETCONTRAST);
    display.ssd1306_command(0xFF);
    display.fillScreen(SSD1306_WHITE);
    display.display();
    consoleLog("[OLED] Sent. Did the screen light up white?");
#else
    consoleLog("[OLED] Command unavailable: OLED SSD1306 is not configured.");
#endif
  }
  else if (cmd == "oledsh") {
#if defined(DISPLAY_SSD1306)
    consoleLog("[OLED] Forcing SH1106 (1.3 inch) initialization sequence...");
    display.ssd1306_command(0xAE);
    display.ssd1306_command(0xAD);
    display.ssd1306_command(0x8B);
    display.ssd1306_command(0x81);
    display.ssd1306_command(0xFF);
    display.ssd1306_command(0xAF);
    display.fillScreen(SSD1306_WHITE);
    display.display();
    consoleLog("[OLED] SH1106 sequence sent.");
#else
    consoleLog("[OLED] Command unavailable: OLED SSD1306 is not configured.");
#endif
  }
  else if (cmd == "status") {
    char buf[128];
    snprintf(buf, sizeof(buf), "[STATUS] T: %.1fC | Set: %.0fC | Heap: %u B | Uptime: %lu s | SSR: %s", 
             temp_f, target_temp, (unsigned)ESP.getFreeHeap(), (unsigned long)(millis() / 1000UL), ssr_on ? "ON" : "OFF");
    consoleLog(buf);
  } 
  else if (cmd == "reboot") {
    consoleLog("[SYS] Rebooting controller...");
    restart_at = millis() + 1000;
  } 
  else if (cmd == "stop") {
    stopHeating();
    consoleLog("[CMD] Heating stopped.");
    forceTele = true;
  } 
  else if (cmd == "fan on") {
    fan_manual = true;
    consoleLog("[CMD] Fan forced ON");
    forceTele = true;
  } 
  else if (cmd == "fan off") {
    fan_manual = false;
    consoleLog("[CMD] Fan forced OFF");
    forceTele = true;
  } 
  else if (cmd == "mute on") {
    buzzer.mute = true;
    cfg_save = true;
    consoleLog("[CMD] Buzzer MUTED");
  } 
  else if (cmd == "mute off") {
    buzzer.mute = false;
    cfg_save = true;
    consoleLog("[CMD] Buzzer UNMUTED");
  } 
  else if (cmd.startsWith("target ")) {
    float nt = cmd.substring(7).toFloat();
    if (nt >= 0 && nt <= (limitTemp() - TARGET_MARGIN)) {
      setTarget(nt);
      strlcpy(profile.name, "Manual", sizeof(profile.name));
      consoleLog("[CMD] Target set to " + String((int)nt) + " C");
      forceTele = true;
    } else {
      consoleLog("[ERR] Target out of range!");
    }
  } 
  else if (cmd == "scan") {
    triggerAsyncWifiScan();
    consoleLog("[CMD] Wi-Fi scan initiated...");
  } 
  else {
    consoleLog("[ERR] Unknown command. Type 'help'.");
  }
}

void sendConfig(AsyncWebSocketClient *c) {
  DynamicJsonDocument d(2048);
  d["type"] = "config";
  d["ssid"] = wifi_ssid;
  d["mq_en"] = mqtt_enabled; d["mq_srv"] = mqtt_server; d["mq_prt"] = mqtt_port;
  d["mq_topic"] = mqtt_topic;  d["mq_usr"] = mqtt_user;
  d["sensor"] = CFG_NAMES[cfg_sensor];
  d["kp"] = Kp; d["ki"] = Ki; d["kd"] = Kd;
  d["mute"] = buzzer.mute;
  d["stby_m"] = standby_timeout_min;
  d["tot_m"] = lifetime_heat_min;
  d["r_cyc"] = reflow_cycles_count;

#if defined(ESP32)
  d["board"] = "ESP32";
#else
  d["board"] = "ESP8266";
#endif

  d["fw"]   = AUTO_FW_VERSION;                 // версия прошивки и дата сборки (страница и проверка обновлений)
  d["bd"]   = AUTO_BUILD_DATE;
  d["rst"]  = getBoardResetReason();           // ИСПРАВЛЕНИЕ: кроссплатформенный сброс
  d["chip"] = getBoardChipId();                // ИСПРАВЛЕНИЕ: кроссплатформенный Chip ID

  JsonArray prof_arr = d.createNestedArray("profiles");
  for (uint8_t i = 0; i < 4; i++) {
    JsonObject p = prof_arr.createNestedObject();
    p["id"]     = i;
    p["name"]   = profile.list[i].name;
    p["desc"]   = profile.list[i].desc;
    p["pre"]    = (int)profile.list[i].preheat;
    p["soak"]   = (int)profile.list[i].soak;
    p["soak_t"] = profile.list[i].soak_t;
    p["ref"]    = (int)profile.list[i].reflow;
    p["ref_t"]  = profile.list[i].reflow_t;
  }

  String out;
  serializeJson(d, out);
  c->text(out);
}

const char* mqStatus() {
  return mqtt_enabled ? (mqttClient.connected() ? "CONNECTED" : "CONNECTING") : "DISABLED";
}

void sendTelemetry() {
  if (ws.count() == 0) return;
  char buf[384];
  bool w_ok = (WiFi.status() == WL_CONNECTED);
  
  // ИСПРАВЛЕНИЕ: Экранируем кавычки в имени SSID
  String safe_ssid = w_ok ? WiFi.SSID() : "";
  safe_ssid.replace("\\", "\\\\");   // сначала обратная косая (иначе a\b превращается в a<backspace>)
  safe_ssid.replace("\"", "\\\"");

  snprintf(buf, sizeof(buf),
    "{\"type\":\"t\",\"t\":%.2f,\"g\":%.0f,\"p\":%.0f,\"h\":%d,\"s\":%d,\"f\":%d,\"ft\":\"%s\","
    "\"sn\":\"%s\",\"ok\":%d,\"w\":\"%s\",\"mq\":\"%s\",\"oled\":%d,"
    "\"wifi_ok\":%d,\"ssid\":\"%s\",\"ip\":\"%s\",\"prof\":\"%s\",\"phase\":\"%s\",\"stby\":%d,\"fan\":%d,\"tune\":%d,\"tune_c\":%d}",
    temp_valid ? temp_f : 0.0f, target_temp, output_power, is_heating ? 1 : 0, ssr_on ? 1 : 0,
    fault, FAULT_NAMES[fault], SENSOR_NAMES[sensor], temp_valid ? 1 : 0,
    temp_valid ? "" : SS_NAMES[sensor_st], mqStatus(), oled_ok ? 1 : 0,
    w_ok ? 1 : 0, safe_ssid.c_str(), w_ok ? WiFi.localIP().toString().c_str() : "",
    profile.name, PHASE_NAMES[profile.current_phase],
    (standby_state == STBY_STANDBY) ? 1 : 0,
    fan_active ? 1 : 0,
    (tune_state == TUNE_RUNNING) ? 1 : 0,
    tune_cycles);
  ws.textAll(buf);

  char sbuf[256];
  snprintf(sbuf, sizeof(sbuf),
    "{\"type\":\"stat\",\"wh\":%.2f,\"s_sec\":%u,\"r_cyc\":%u,\"tot_m\":%u,\"heap\":%u,\"mfb\":%u,\"up\":%u}",
    session_wh, session_heat_sec, reflow_cycles_count, lifetime_heat_min,
    (unsigned)ESP.getFreeHeap(), (unsigned)getLargestFreeBlock(), (unsigned)(millis() / 1000UL));   // ИСПРАВЛЕНИЕ: кроссплатформенный блок памяти
  ws.textAll(sbuf);
}

// ИСПРАВЛЕНИЕ: Асинхронное сканирование Wi-Fi (не блокирует процессор)
void triggerAsyncWifiScan() {
  if (!wifi_scan_running) {
    wifi_scan_running = true;
    // Включаем AP_STA только если столик не подключен к домашнему роутеру!
    if (WiFi.status() != WL_CONNECTED && !(WiFi.getMode() & WIFI_STA)) {
      WiFi.mode(WIFI_AP_STA);
    }
    int16_t res = WiFi.scanNetworks(true); // Асинхронно!
  }
}

void checkWifiScanResults() {
  if (!wifi_scan_running) return;
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_FAILED) {
    wifi_scan_running = false; // Сброс при сбое скана
  }
  else if (n >= 0) {
    wifi_scan_running = false;
    DynamicJsonDocument doc(1536);
    doc["type"] = "scan";
    JsonArray arr = doc.createNestedArray("list");
    for (int i = 0; i < n; ++i) {
      JsonObject obj = arr.createNestedObject();
      obj["s"] = WiFi.SSID(i);
      int q = 2 * (WiFi.RSSI(i) + 100);
      obj["r"] = constrain(q, 0, 100);
    }
    String out;
    serializeJson(doc, out);
    ws.textAll(out);
    WiFi.scanDelete();
  }
}

void handleCommand(AsyncWebSocketClient *c, JsonDocument &d) {
  if (web_pin[0] && strcmp(d["pin"] | "", web_pin) != 0) { c->text("{\"type\":\"denied\"}"); return; }
  const char *a = d["a"] | "";
  resetActivityTimer();

  if (!strcmp(a, "set_stby")) {
    standby_timeout_min = d["m"] | 10;
    cfg_save = true;
  } else if (!strcmp(a, "reset_stats")) {
    session_wh = 0.0f;
    session_heat_sec = 0;
    if (d["all"] | false) {
      lifetime_heat_min = 0;
      reflow_cycles_count = 0;
      cfg_save = true;
    }
    buzzer.play(SND_CLICK);
    forceTele = true;
  } else if (!strcmp(a, "tune_start")) {
    startAutoTune();
  } else if (!strcmp(a, "fan")) {
    fan_manual = d["on"] | false;
    buzzer.play(SND_CLICK);
    forceTele = true;
  } else if (!strcmp(a, "heat")) {
    if (d["on"] | false) { profile.stop(); startHeating(); }
    else stopHeating();
  } else if (!strcmp(a, "mute")) {
    buzzer.mute = d["v"] | false;
    cfg_save = true;
    if (!buzzer.mute) buzzer.play(SND_CLICK);
  } else if (!strcmp(a, "start_prof_idx")) {
    uint8_t idx = d["idx"] | 0;
    if (fault == F_NONE && temp_valid && idx < 4 && profile.list[idx].reflow <= limitTemp() - TARGET_MARGIN) {
      profile.startByIndex(idx);
      startHeating();
    }
  } else if (!strcmp(a, "save_prof")) {
    // ИСПРАВЛЕНИЕ: Жесткая валидация параметров профиля
    uint8_t idx = d["idx"] | 0;
    int pre = d["pre"] | 150;
    int soak = d["soak"] | 165;
    int soak_t = d["soak_t"] | 60;
    int ref = d["ref"] | 215;
    int ref_t = d["ref_t"] | 25;
    const char* p_name = d["name"] | "Prof";

    if (idx < 4 && strlen(p_name) > 0 &&
        pre >= 50 && pre <= 200 &&
        soak >= (pre + 5) && soak <= 220 &&
        soak_t >= 10 && soak_t <= 300 &&
        ref >= (soak + 5) && ref <= (int)(limitTemp() - TARGET_MARGIN) &&
        ref_t >= 5 && ref_t <= 120) {
      strlcpy(profile.list[idx].name, p_name, sizeof(profile.list[idx].name));
      strlcpy(profile.list[idx].desc, d["desc"] | "", sizeof(profile.list[idx].desc));
      cleanText(profile.list[idx].name);                // убираем " ' \ < > & и управляющие символы
      cleanText(profile.list[idx].desc);
      if (!profile.list[idx].name[0]) strlcpy(profile.list[idx].name, "Prof", sizeof(profile.list[idx].name));
      profile.list[idx].preheat  = pre;
      profile.list[idx].soak     = soak;
      profile.list[idx].soak_t   = soak_t;
      profile.list[idx].reflow   = ref;
      profile.list[idx].reflow_t = ref_t;
      saveProfiles();
      buzzer.play(SND_CLICK);
      forceTele = true;
    } else {
      buzzer.play(SND_FAULT); // Ошибка валидации
    }
    sendConfig(c);   // браузер получает реальные значения (при отказе интерфейс не должен показывать несохранённые)
  } else if (!strcmp(a, "target")) {
    if (profile.is_active) stopHeating();
    setTarget(d["v"] | target_temp);
    if (d.containsKey("name")) strlcpy(profile.name, d["name"] | "Manual", sizeof(profile.name));
    else strlcpy(profile.name, "Manual", sizeof(profile.name));
    buzzer.play(SND_CLICK);
  } else if (!strcmp(a, "ack")) {
    fault = F_NONE;
    buzzer.play(SND_CLICK);
  } else if (!strcmp(a, "console_en")) {
    web_console_enabled = d["en"] | false;
    if (web_console_enabled) consoleLog("[SYS] Web Console connected.");
  } else if (!strcmp(a, "cmd")) {
    const char* txt = d["text"] | "";
    if (strlen(txt) > 0) {
      consoleLog(String("> ") + txt);
      handleConsoleCommand(txt);
    }
  } else if (!strcmp(a, "scan")) {
    triggerAsyncWifiScan();
  } else if (!strcmp(a, "sensor")) {
    const char *v = d["v"] | "auto";
    for (uint8_t i = 0; i < 4; i++) if (!strcmp(v, CFG_NAMES[i])) cfg_sensor = i;
    stopHeating(); fault = F_NONE;
    apply_sensor = true; cfg_save = true;
  } else if (!strcmp(a, "pid")) {
    float kp = d["kp"] | Kp, ki = d["ki"] | Ki, kd = d["kd"] | Kd;
    if (okf(kp) && okf(ki) && okf(kd) &&
        kp >= 0 && kp <= 1000 && ki >= 0 && ki <= 100 && kd >= 0 && kd <= 1000) {
      Kp = kp; Ki = ki; Kd = kd; PID_I = 0; cfg_save = true;
    }
  } else if (!strcmp(a, "net")) {
    stopHeating();
    strlcpy(wifi_ssid, d["ssid"] | "", sizeof(wifi_ssid));
    setSecret(wifi_pass, sizeof(wifi_pass), d["pass"] | "");
    setSecret(web_pin, sizeof(web_pin), d["newpin"] | "");
    cfg_save = true;
    restart_at = millis() + 1000;
  } else if (!strcmp(a, "mqtt")) {
    mqtt_enabled = d["en"] | false;
    strlcpy(mqtt_server, d["srv"] | "", sizeof(mqtt_server));
    mqtt_port = d["port"] | 1883;
    strlcpy(mqtt_topic, d["top"] | "home/reflow_plate", sizeof(mqtt_topic));
    strlcpy(mqtt_user, d["usr"] | "", sizeof(mqtt_user));
    setSecret(mqtt_pass, sizeof(mqtt_pass), d["pass"] | "");
    cfg_save = true; mqtt_reconf = true;
  }
  forceTele = true;
}

void onWsEvent(AsyncWebSocket *s, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
  if (type == WS_EVT_CONNECT) { sendConfig(client); forceTele = true; }
  else if (type == WS_EVT_DATA) {
    AwsFrameInfo *info = (AwsFrameInfo*)arg;
    if (!(info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT)) return;
    DynamicJsonDocument d(1024);
    if (!deserializeJson(d, data, len)) handleCommand(client, d);
  }
}

static uint32_t mqtt_last_try = 0, mqtt_retry_ms = MQTT_RETRY_MIN_MS;   // состояние попыток подключения к брокеру
void handleMQTT(uint32_t now) {
  if (mqtt_reconf) {
    mqtt_reconf = false;
    if (mqttClient.connected()) mqttClient.disconnect();
    mqttClient.setServer(mqtt_server, mqtt_port);
    mqtt_last_try = 0; mqtt_retry_ms = MQTT_RETRY_MIN_MS;     // новые настройки — пробуем сразу
  }
  if (!mqtt_enabled || WiFi.status() != WL_CONNECTED) return;

  if (!mqttClient.connected()) {
    if (now - mqtt_last_try < mqtt_retry_ms) return;
    // connect() блокирует loop() на время таймаута: во время профиля и автотюна не пытаемся совсем
    if (profile.is_active || tune_state == TUNE_RUNNING) return;
    mqtt_last_try = now;
    char cid[32], will[80];
    snprintf(cid, sizeof(cid), "ReflowPlate-%06x", (unsigned)getBoardChipId()); // ИСПРАВЛЕНИЕ: кроссплатформенный Chip ID
    snprintf(will, sizeof(will), "%s/status", mqtt_topic);
    if (mqttClient.connect(cid, mqtt_user[0] ? mqtt_user : NULL, mqtt_pass[0] ? mqtt_pass : NULL, will, 0, true, "offline")) {
      mqttClient.publish(will, "online", true);
      mqtt_retry_ms = MQTT_RETRY_MIN_MS;
    } else {
      mqtt_retry_ms = (mqtt_retry_ms * 2 > MQTT_RETRY_MAX_MS) ? MQTT_RETRY_MAX_MS : mqtt_retry_ms * 2;   // экспоненциальная пауза
    }
    return;
  }

  mqttClient.loop();
  static uint32_t last_pub = 0;
  if (now - last_pub >= 1000) {
    last_pub = now;
    char buf[256];
    snprintf(buf, sizeof(buf),
      "{\"temperature\":%.1f,\"target\":%.0f,\"power\":%.0f,\"state\":\"%s\",\"fault\":\"%s\",\"sensor\":\"%s\",\"phase\":\"%s\"}",
      temp_valid ? temp_f : 0.0f, target_temp, output_power, is_heating ? "ON" : "OFF",
      FAULT_NAMES[fault], SENSOR_NAMES[sensor], PHASE_NAMES[profile.current_phase]);
    mqttClient.publish(mqtt_topic, buf);
  }
}

void setupWifi() {
  WiFi.persistent(false);
  WiFi.disconnect(true);
  delay(100);

#if defined(ESP32)
  WiFi.setSleep(false);                 // Запрещаем ESP32 спать по Wi-Fi (пинг 1-2 мс)
  WiFi.setTxPower(WIFI_POWER_15dBm);
#elif defined(ESP8266)
  WiFi.setSleepMode(WIFI_NONE_SLEEP);   // Запрещаем ESP8266 спать по Wi-Fi (пинг 1-2 мс)
#endif

  WiFi.hostname(HOST);

  bool connected = false;
  if (wifi_ssid[0] != 0) {
    Serial.printf("[NET] Connecting to: %s\n", wifi_ssid);
    WiFi.mode(WIFI_STA);
    WiFi.begin(wifi_ssid, wifi_pass);
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) { delay(300); Serial.print("."); }
    Serial.println();
    connected = (WiFi.status() == WL_CONNECTED);
  }

  if (connected) {
    WiFi.softAPdisconnect(true); // Физически отключаем точку доступа в домашней сети
    WiFi.mode(WIFI_STA);        // Переводим радиомодуль в чистый клиентский режим
    Serial.printf("[NET] SUCCESS! Connected. IP: %s (AP DISABLED)\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println(F("[NET] Router connection failed! Starting AP mode..."));
    WiFi.mode(WIFI_AP);
#if defined(ESP32)
    WiFi.setTxPower(WIFI_POWER_11dBm); // Безопасная мощность: ток снижен до 160 мА, USB не выбивает!
#endif
    WiFi.softAP(AP_SSID, AP_PASS);
    Serial.printf("[NET] AP SSID: %s (IP: 192.168.4.1)\n", AP_SSID);
  }
}

void setup() {
  // Пин SSR переводим в LOW немедленно первой строкой до любых инициализаций!
  pinMode(PIN_SSR, OUTPUT);
  digitalWrite(PIN_SSR, LOW);

#if defined(ESP32)
  // Вместо отключения защиты питания снижаем пиковую мощность передатчика Wi-Fi,
  // чтобы не вызывать просадку шины 3.3V (см. setupWifi)
#endif

  buzzer.init();

  Serial.begin(115200);
  Serial.println();
  loadConfig();
  loadProfiles();

  pinMode(PIN_MAX_CS, OUTPUT);  digitalWrite(PIN_MAX_CS, HIGH);
  pinMode(PIN_MAX_SCK, OUTPUT); digitalWrite(PIN_MAX_SCK, LOW);
  pinMode(PIN_MAX_SO, INPUT);

  pinMode(PIN_ENC_CLK, INPUT_PULLUP);
  pinMode(PIN_ENC_DT, INPUT_PULLUP);
  pinMode(PIN_ENC_SW, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_ENC_CLK), isrEncoder, FALLING);

  #if defined(DISPLAY_ST7789) && defined(ESP32)
  oled_ok = initTFT();
  Serial.printf("[TFT] ST7789 Color IPS (240x135): %s\n", oled_ok ? "INITIALIZED OK" : "NOT FOUND");
  if (oled_ok) drawSplashST7789();
#elif defined(DISPLAY_NOKIA5110) && defined(ESP32)
  oled_ok = initNokia();
  Serial.printf("[LCD] Nokia 5110 PCD8544 (84x48): %s\n", oled_ok ? "INITIALIZED OK" : "NOT FOUND");
  if (oled_ok) drawSplashNokia();
#elif defined(DISPLAY_SSD1306)
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  Wire.setClock(100000);

  oled_ok = initOled();
  Serial.printf("[OLED] Display status: %s\n", oled_ok ? "INITIALIZED OK" : "NOT FOUND");
  if (oled_ok) drawSplash();
#else
  // Режим Headless
  #if defined(ESP8266)
    Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL); // Шина нужна для расширителя PCF8574
  #endif
  oled_ok = false;
  Serial.println(F("[SYS] Running in HEADLESS mode (No display compiled)."));
#endif

  #if defined(ESP32)
  // Стандарт Intel 25 кГц (ультразвуковой бесшумный ШИМ кулера)
  ledcSetup(2, 25000, 8); // Канал 2, 25 кГц, 8 бит (0-255)
  ledcAttachPin(PIN_FAN, 2);
  ledcWrite(2, 0);        // Кулер выключен со старта

  pinMode(PIN_BTN_BACK, INPUT_PULLUP);
  pinMode(PIN_BTN_CONF, INPUT_PULLUP);
  Serial.println(F("[HW] ESP32 Mode: Hardware PWM Fan (25kHz) & Direct GPIOs configured."));
#else
  pcf_found = initPCF8574();
  Serial.printf("PCF8574 Expander: %s (Addr: 0x%02X)\n", pcf_found ? "found" : "not found", pcf_address);
#endif

  applySensor();
  setupWifi();

  espClient.setTimeout(1000);
  mqttClient.setSocketTimeout(1);
  mqttClient.setBufferSize(512);

  ws.onEvent(onWsEvent);
  server.addHandler(&ws);
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *r) {
    AsyncWebServerResponse *response = r->beginResponse(200, "text/html", index_html_gz, index_html_gz_len);
    response->addHeader("Content-Encoding", "gzip");
    r->send(response);
  });

  // ================= НАДЁЖНЫЙ RAW BINARY OTA ОБРАБОТЧИК =================
  static bool ota_aborted = false;

  server.on("/update", HTTP_POST, 
    [](AsyncWebServerRequest *request) {
      bool failed = ota_aborted || Update.hasError();
      if (failed) {
        Serial.print(F("[OTA] Failed: "));
        Update.printError(Serial);
      }
      request->send(200, "text/plain", failed ? "FAIL" : "OK");
      ota_percent = -1; // СНИМАЕМ БЛОКИРОВКУ С LOOP!
      if (!failed) restart_at = millis() + 600;
    },
    NULL, // onUpload (не нужен для raw body)
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
      if (!index) ota_aborted = false;
      if (ota_aborted) return;

      // Проверка PIN-кода через заголовок
      const AsyncWebHeader* h = request->getHeader("X-PIN");
      if (web_pin[0] && (!h || h->value() != web_pin)) {
        ota_aborted = true; // Помечаем как фатальную ошибку!
        return;
      }

      if (!index) {
        stopHeating();
        Serial.printf("[OTA] Start raw binary upload. Total size: %u bytes\n", total);

        // 1. Проверка минимального размера пакета и стандартного Magic Byte
        if (len < 16 || data[0] != 0xE9) {
          Serial.println(F("[OTA] Rejected: Invalid firmware magic byte (not 0xE9)!"));
          ota_aborted = true;
          return;
        }

        // 2. Аппаратная проверка целевого микроконтроллера (защита от чужого чипа)
#if defined(ESP8266)
        // У бинарника ESP8266 адрес сегмента IRAM 0x4010xxxx (байт 11 = 0x40, байт 10 = 0x10)
        if (data[11] != 0x40 || data[10] != 0x10) {
          Serial.println(F("[OTA] Rejected: Firmware is compiled for ESP32, cannot flash to ESP8266!"));
          ota_aborted = true;
          return;
        }
#elif defined(ESP32)
        // У бинарника ESP32 по смещению 12..13 записан chip_id == 0x0000 (ESP32 Classic)
        uint16_t chip_id = data[12] | (data[13] << 8);
        if (chip_id != 0x0000 || data[11] == 0x40) {
          Serial.println(F("[OTA] Rejected: Firmware is compiled for ESP8266, cannot flash to ESP32!"));
          ota_aborted = true;
          return;
        }
#endif
        
        uint32_t maxSpace = ESP.getFreeSketchSpace();
        if (total > maxSpace) {
          Serial.println(F("[OTA] Error: File is too large for free sketch space!"));
          ota_aborted = true;
          return;
        }

        if (!Update.begin(total, U_FLASH)) {
          Serial.print(F("[OTA] Begin error: "));
          Update.printError(Serial);
          ota_aborted = true;
          return;
        }

        resetActivityTimer();
        ota_percent = 0;
      }

      if (!Update.hasError() && len > 0) {
        if (Update.write(data, len) != len) {
          Serial.print(F("[OTA] Write error: "));
          Update.printError(Serial);
        }
      }

      ota_last_chunk = millis();
      if (total > 0) {
        int pct = (int)(((uint64_t)(index + len) * 100ULL) / total);
        ota_percent = pct > 99 ? 99 : pct;
      }

      if (index + len == total) {
        if (Update.end(true)) {
          Serial.printf("[OTA] Success! Transferred %u B. Rebooting...\n", total);
        } else {
          Serial.print(F("[OTA] End error: "));
          Update.printError(Serial);
        }
      }
      yield(); // Договариваемся со стеком TCP и FreeRTOS, чтобы соединение не рвалось при записи во Flash!
    }
  );

  server.onNotFound([](AsyncWebServerRequest *r) { r->send(404, "text/plain", "Not found"); });
  server.begin();

  last_tick = window_start = millis();
  buzzer.play(SND_CLICK);
}

void loop() {
  uint32_t now = millis();
  ws.cleanupClients();

  // ПЕРЕЗАГРУЗКА ИМЕЕТ НАИВЫСШИЙ ПРИОРИТЕТ:
  if (restart_at && now > restart_at) { 
    digitalWrite(PIN_SSR, LOW);
    Serial.println(F("[SYS] Rebooting NOW..."));
    Serial.flush();
    #if defined(ESP8266)
      ESP.reset(); // Железный аппаратный сброс ROM-загрузчика на ESP8266
    #else
      ESP.restart();
    #endif
  }

  // ВО ВРЕМЯ ПРОШИВКИ (OTA) ОБНОВЛЯЕМ ЭКРАН И ЗАМОРАЖИВАЕМ ОСТАЛЬНЫЕ ЗАДАЧИ:
  if (ota_percent >= 0) {
    if (ota_percent < 100 && now - ota_last_chunk > 15000UL) {   // загрузка оборвалась (Wi-Fi, закрытая вкладка)
      Update.end(false);                                         // сбрасывает состояние Updater
      ota_percent = -1;                                          // снимаем заморозку loop()
      Serial.println(F("[OTA] Timeout: upload aborted"));
      return;
    }
    static int last_drawn_pct = -1;
    if (ota_percent != last_drawn_pct) {
      last_drawn_pct = ota_percent;
      drawOtaProgress(); // Отрисовывает прогресс-бар на текущем активном экране
    }
    delay(1);
    return;
  }

  buzzer.tick(now);
  checkWifiScanResults(); // Проверка асинхронного скана сетей

  if (cfg_save)     { cfg_save = false; saveConfig(); }
  if (apply_sensor) { apply_sensor = false; applySensor(); }

  pollInputs(now);
  menuTick(now);

  if (now - last_tick >= SAMPLE_MS) {
    controlTick(now);
    if (!oled_ok && now - oled_probe > 10000) { oled_probe = now; oled_ok = initOled(); }

    if (!is_heating && !profile.is_active && temp_f < 50.0f && !oled_sleeping &&
        (now - last_activity_time > 15UL * 60UL * 1000UL)) {
      if (oled_ok) {
#if defined(DISPLAY_ST7789) && defined(ESP32)
        tft.enableDisplay(false);
        tft.enableSleep(true);
#elif defined(DISPLAY_NOKIA5110) && defined(ESP32)
        display.clearDisplay();
        display.display();
#elif defined(DISPLAY_SSD1306)
        display.ssd1306_command(SSD1306_DISPLAYOFF);
#endif
        oled_sleeping = true;
      }
    }

    if (!oled_sleeping) {
      drawOled();
    }
  }
  updateSSR(now);

  if (now - last_energy_calc >= 1000) {
    last_energy_calc = now;
    if (is_heating && fault == F_NONE) {
      session_heat_sec++;
      float current_watts = HEATER_RATED_WATTS * (output_power / 100.0f);
      session_wh += current_watts / 3600.0f;

      if (session_heat_sec % 60 == 0) {
        lifetime_heat_min++;
        if (lifetime_heat_min % 30 == 0) cfg_save = true;
      }
    }
  }

  static uint32_t last_tele = 0;
  if (forceTele || now - last_tele >= 1000) { forceTele = false; last_tele = now; sendTelemetry(); }

  static bool mdns_up = false;
  if (!mdns_up && WiFi.status() == WL_CONNECTED) {
    mdns_up = MDNS.begin(HOST);
    if (mdns_up) MDNS.addService("http", "tcp", 80);
  }
#if defined(ESP8266)
  if (mdns_up) MDNS.update();
#endif

  handleMQTT(now);
}
