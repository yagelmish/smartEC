

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <PubSubClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <esp_sleep.h>
#include <sys/time.h>
#include "secrets.h"

const char *mqtt_server = SECRET_MQTT_SERVER;

const char *provision_key = SECRET_PROVISION_KEY;
const char *provision_secret = SECRET_PROVISION_SECRET;

WiFiClientSecure espClient;
PubSubClient mqttClient(espClient);

#define PULSE_PIN GPIO_NUM_4
#define RESET_BUTTON 0
#define LED_PIN 2

// ==== הגדרת תדירות שידור (השאר רק שורה אחת פעילה) ====
#define TIME_TO_SLEEP_SEC 3600ULL // מצב רגיל - שידור כל שעה
// #define TIME_TO_SLEEP_SEC 60ULL // מצב בדיקה - שידור כל דקה
//  ======================================================

// ============================================================
// זיכרון RTC - נשמר ברציפות בזמן שינה עמוקה
// ============================================================
RTC_DATA_ATTR volatile uint32_t pulse_count = 0;
RTC_DATA_ATTR uint16_t pulses_per_kwh_rtc = 100;
RTC_DATA_ATTR float initial_kwh_rtc = 0.0f;
RTC_DATA_ATTR uint32_t last_hourly_pulse_count = 0;
RTC_DATA_ATTR bool pending_power_loss_alert = false;
RTC_DATA_ATTR uint32_t last_sync_epoch_sec = 0; // חותמת זמן RTC שנשמרת בשינה
RTC_DATA_ATTR uint32_t debounce_time_ms = 80;   // זמן סינון רעשים מותאם אישית (ברירת מחדל)

// --- משתני RTC להתחברות WiFi מהירה ---
RTC_DATA_ATTR uint32_t rtc_ip = 0;
RTC_DATA_ATTR uint32_t rtc_gw = 0;
RTC_DATA_ATTR uint32_t rtc_sn = 0;
RTC_DATA_ATTR uint8_t rtc_bssid[6] = {0};
RTC_DATA_ATTR uint8_t rtc_channel = 0;
RTC_DATA_ATTR bool rtc_wifi_valid = false;

volatile bool pulse_interrupt_enabled = false;
volatile uint32_t last_isr_millis = 0;

Preferences prefs;
WebServer server(80);
DNSServer dnsServer;
const byte DNS_PORT = 53;

const char config_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="he" dir="rtl">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>הגדרת מונה חשמל</title>
  <style>
    * { box-sizing: border-box; }
    body { font-family: system-ui, -apple-system, sans-serif; background: #f0f2f5; display: flex; justify-content: center; align-items: center; min-height: 100vh; margin: 0; padding: 15px; color: #212529; }
    .card { background: white; padding: 25px; border-radius: 12px; box-shadow: 0 4px 15px rgba(0,0,0,0.1); width: 100%; max-width: 340px; }
    h2 { margin-top: 0; margin-bottom: 8px; text-align: center; font-size: 20px; }
    .badge-box { text-align: center; margin-bottom: 15px; }
    .badge { display: inline-block; background: #e7f1ff; color: #0d6efd; font-size: 12px; font-weight: bold; padding: 3px 10px; border-radius: 20px; }
    .badge-success { background: #d1e7dd; color: #0f5132; }
    .instructions { background: #f8f9fa; border: 1px solid #e9ecef; border-radius: 8px; padding: 14px; margin-bottom: 16px; line-height: 1.5; font-size: 14px; }
    .instructions p { margin: 0 0 10px 0; }
    .instructions p:last-child { margin-bottom: 0; font-weight: 500; }
    .btn { display: block; width: 100%; padding: 11px; background: #007bff; color: white; border: none; border-radius: 6px; font-size: 15px; font-weight: bold; cursor: pointer; text-align: center; }
    .btn:hover { background: #0056b3; }
    .btn-retry { background: #dc3545; margin-top: 15px; }
    .btn-retry:hover { background: #bb2d3b; }
    
    .status-area { display: none; text-align: center; padding: 15px 5px 5px 5px; }
    .spinner { width: 44px; height: 44px; margin: 0 auto 12px auto; border: 4px solid #e9ecef; border-top: 4px solid #007bff; border-radius: 50%; animation: spin 0.9s linear infinite; }
    @keyframes spin { 0% { transform: rotate(0deg); } 100% { transform: rotate(360deg); } }
    
    .icon-svg { width: 52px; height: 52px; margin: 0 auto 10px auto; display: block; }
    .status-title { font-weight: bold; font-size: 15px; margin-bottom: 5px; }
    .status-sub { font-size: 13px; color: #6c757d; }
    .error-msg { background: #fff5f5; border: 1px solid #f8d7da; border-radius: 8px; padding: 12px; color: #842029; font-size: 13.5px; line-height: 1.45; text-align: right; }
    
    label { font-size: 13px; font-weight: bold; display: block; margin-top: 10px; color: #495057; }
    input { width: 100%; padding: 9px; margin-top: 5px; border: 1px solid #ccc; border-radius: 6px; box-sizing: border-box; font-size: 14px; }
    input[readonly] { background-color: #e9ecef; color: #495057; cursor: not-allowed; border: 1px solid #ced4da; }
    .field-hint { font-size: 11px; color: #198754; font-weight: bold; margin-top: 3px; display: block; }
    input[type="submit"] { background: #007bff; color: white; border: none; margin-top: 18px; font-weight: bold; cursor: pointer; padding: 11px; border-radius: 6px; }
    input[type="submit"]:hover { background: #0056b3; }
  </style>
</head>
<body>
  <div class="card">
    <!-- שלב 1: בדיקת תקינות החיבור ומדידת אורך פולס -->
    <div id="step1">
      <h2>הגדרת מונה חשמל</h2>
      <div class="badge-box"><span class="badge">שלב 1: בדיקת תקינות החיבור</span></div>
      
      <div id="instBox" class="instructions">
        <p>חבר את מכשיר למונה החשמל שלך, ו<strong>הפעל מכשיר בעל צריכת חשמל גבוהה</strong> (דוד חשמל, מזגן וכדו').</p>
        <p>לאחר שחיברת את המונה לחץ כאן לבדיקת תקינות החיבור</p>
      </div>

      <button type="button" class="btn" id="startBtn" onclick="startCheck()">בדיקת תקינות החיבור</button>
      
      <div id="skipBox" style="text-align: center; margin-top: 14px;">
        <a href="javascript:void(0)" onclick="skipToManual()" style="color: #6c757d; font-size: 13px; text-decoration: underline;">דילוג על בדיקת החיבור (לא מומלץ)</a>
      </div>

      <!-- מצב טעינה / בדיקה -->
      <div id="loadingArea" class="status-area">
        <div class="spinner"></div>
        <div class="status-title">בודק את החיבור למונה...</div>
        <div class="status-sub">מאמת את מדידת הצריכה...</div>
        <div style="margin-top: 12px; font-size: 13px; color: #495057;">
          <div>זמן לסיום הבדיקה:</div>
          <div id="timerCountdown" style="font-size: 22px; font-weight: bold; color: #0d6efd; margin-top: 2px; font-family: monospace;">2:00</div>
        </div>
      </div>

      <!-- מצב הצלחה -->
      <div id="successArea" class="status-area">
        <svg class="icon-svg" viewBox="0 0 52 52">
          <circle cx="26" cy="26" r="23" stroke="#198754" stroke-width="3" fill="#e8f5e9"/>
          <path d="M14 27 l8 8 l16 -16" stroke="#198754" stroke-width="3.5" fill="none" stroke-linecap="round" stroke-linejoin="round"/>
        </svg>
        <div class="status-title" style="color:#198754;">חיבור תקין זוהה בהצלחה!</div>
        <div class="status-sub" id="pulseStats"></div>
        <div class="status-sub" style="margin-top:6px; color:#0d6efd; font-weight:500;">עובר לשלב הזנת הפרטים...</div>
      </div>

      <!-- מצב כשל / שגיאה -->
      <div id="errorArea" class="status-area">
        <svg class="icon-svg" viewBox="0 0 52 52">
          <circle cx="26" cy="26" r="23" stroke="#dc3545" stroke-width="3" fill="#fff5f5"/>
          <line x1="26" y1="15" x2="26" y2="30" stroke="#dc3545" stroke-width="3.5" stroke-linecap="round"/>
          <circle cx="26" cy="37" r="2" fill="#dc3545"/>
        </svg>
        <div class="error-msg">
          המכשיר לא מחובר כראוי, יש לבדוק את החיבור, <strong>להפעיל מכשיר בעל צריכת חשמל גבוהה</strong> ולנסות שוב.
        </div>
        <button type="button" class="btn btn-retry" onclick="startCheck()">נסה שוב</button>
        <div style="text-align: center; margin-top: 12px;">
          <a href="javascript:void(0)" onclick="skipToManual()" style="color: #6c757d; font-size: 13px; text-decoration: underline;">דילוג על בדיקת החיבור (לא מומלץ)</a>
        </div>
      </div>
    </div>

    <!-- שלב 2: הזנת פרטים -->
    <div id="step2" style="display:none;">
      <h2>הגדרת מונה חשמל</h2>
      <div class="badge-box"><span class="badge badge-success">שלב 2: הזנת פרטים</span></div>
      <form action="/save" method="POST">
        <label>שם רשת Wi-Fi:</label>
        <input type="text" name="ssid" required maxlength="32" placeholder="SSID" value="%SSID%">
        
        <label>סיסמת Wi-Fi:</label>
        <input type="password" name="pass" minlength="8" maxlength="63" placeholder="Password" value="%PASS%">
        
        <label>קבוע פולסים (Imp/kWh):</label>
        <input type="number" name="imp" value="%IMP%" min="1" max="30000" required>
        
        <label>קריאת מונה התחלתית (kWh):</label>
        <input type="number" step="0.01" name="start_kwh" value="%START_KWH%" min="0" required>
        
        <label>זמן סינון רעשים (ms):</label>
        <input type="number" id="debounceField" name="debounce" value="%DEBOUNCE%" min="10" max="2000" required readonly>
        <span class="field-hint" id="debounceHint">✓ נקבע אוטומטית לפי אורך הפולס שנמדד</span>

        <label>שם המונה (לדוגמה: דירה 1):</label>
        <input type="text" name="meter_name" required maxlength="50" placeholder="הזן את שם המונה" value="%METER_NAME%">
        
        <label>כתובת אימייל (לחיבור המערכת):</label>
        <input type="email" name="customer_email" required maxlength="100" placeholder="your@email.com" value="%EMAIL%">      
        
        <input type="submit" value="שמור והתחל">
      </form>
    </div>
  </div>

  <script>
    var pollTimer = null;
    function resetViews() {
      document.getElementById('loadingArea').style.display = 'none';
      document.getElementById('successArea').style.display = 'none';
      document.getElementById('errorArea').style.display = 'none';
    }

    function formatTime(totalSec) {
      var m = Math.floor(totalSec / 60);
      var s = totalSec % 60;
      return m + ':' + (s < 10 ? '0' : '') + s;
    }

    function startCheck() {
      resetViews();
      document.getElementById('instBox').style.display = 'block';
      document.getElementById('startBtn').style.display = 'none';
      document.getElementById('loadingArea').style.display = 'block';
      document.getElementById('timerCountdown').innerText = '2:00';

      if (pollTimer) clearInterval(pollTimer);

      fetch('/start-test', { method: 'POST' })
        .then(function(r) { return r.json(); })
        .then(function(d) {
          pollTimer = setInterval(pollStatus, 500);
        })
        .catch(function(e) {
          pollTimer = setInterval(pollStatus, 500);
        });
    }

    function skipToManual() {
      if (pollTimer) clearInterval(pollTimer);
      fetch('/stop-test', { method: 'POST' }).catch(function(){});

      var db = document.getElementById('debounceField');
      db.removeAttribute('readonly');
      db.style.backgroundColor = '#ffffff';
      db.style.cursor = 'text';

      var hint = document.getElementById('debounceHint');
      hint.innerText = '✏️ הזנה ידנית של זמן סינון רעשים';
      hint.style.color = '#6c757d';

      document.getElementById('step1').style.display = 'none';
      document.getElementById('step2').style.display = 'block';
    }

    function pollStatus() {
      fetch('/test-status')
        .then(function(r) { return r.json(); })
        .then(function(data) {
          if (data.status === 'success') {
            clearInterval(pollTimer);
            resetViews();
            document.getElementById('instBox').style.display = 'none';
            document.getElementById('skipBox').style.display = 'none';
            document.getElementById('successArea').style.display = 'block';
            document.getElementById('pulseStats').innerText = 'אורך פולס: ' + data.pulse_width + 'ms | זמן סינון נקבע: ' + data.debounce + 'ms';
            
            document.getElementById('debounceField').value = data.debounce;
            document.getElementById('debounceHint').innerText = '✓ נקבע אוטומטית: ' + data.debounce + 'ms (אורך פולס ' + data.pulse_width + 'ms + 30ms)';

            setTimeout(function() {
              document.getElementById('step1').style.display = 'none';
              document.getElementById('step2').style.display = 'block';
            }, 1400);
          } else if (data.status === 'failed') {
            clearInterval(pollTimer);
            resetViews();
            document.getElementById('skipBox').style.display = 'none';
            document.getElementById('errorArea').style.display = 'block';
          } else if (data.status === 'running') {
            if (data.remaining !== undefined) {
              document.getElementById('timerCountdown').innerText = formatTime(data.remaining);
            }
          }
        })
        .catch(function(e) {
          // שגיאת רשת רגעית - ממשיך לדגום
        });
    }
  </script>
</body>
</html>
)rawliteral";

// משתנים גלובליים לשמירת הטוקן מהשרת
String provisioned_token = "";
bool token_received = false;

// פונקציה שתופסת את התשובה מהשרת בזמן ההקצאה (Provisioning)
void mqttProvisionCallback(char *topic, byte *payload, unsigned int length)
{
  String response;
  for (unsigned int i = 0; i < length; i++)
  {
    response += (char)payload[i];
  }
  Serial.println("[PROVISION] Server Response: " + response);

  // חילוץ הטוקן המאובטח מתוך מחרוזת ה-JSON בצורה פשוטה
  int tokenIndex = response.indexOf("\"credentialsValue\":\"");
  if (tokenIndex > 0)
  {
    int startIndex = tokenIndex + 20;
    int endIndex = response.indexOf("\"", startIndex);
    provisioned_token = response.substring(startIndex, endIndex);
    token_received = true;
  }
}

void IRAM_ATTR onPulse()
{
  if (!pulse_interrupt_enabled)
    return;

  uint32_t now = millis();
  // שימוש במשתנה הסינון שהוגדר על ידי המשתמש (ברירת מחדל 80ms)
  if (now - last_isr_millis > debounce_time_ms)
  {
    last_isr_millis = now;
    pulse_count++;
  }
}
void enablePulseInterrupt()
{
  if (!pulse_interrupt_enabled)
  {
    pulse_interrupt_enabled = true;
    last_isr_millis = millis();
    attachInterrupt(digitalPinToInterrupt(PULSE_PIN), onPulse, FALLING);
  }
}

void disablePulseInterrupt()
{
  if (pulse_interrupt_enabled)
  {
    pulse_interrupt_enabled = false;
    detachInterrupt(digitalPinToInterrupt(PULSE_PIN));
  }
}

// ============================================================
// משתנים ופונקציות עבור בדיקת תקינות חיבור ומדידת אורך פולס
// ============================================================
enum PulseTestState {
  PULSE_TEST_IDLE,
  PULSE_TEST_RUNNING,
  PULSE_TEST_SUCCESS,
  PULSE_TEST_FAILED
};

volatile PulseTestState test_state = PULSE_TEST_IDLE;
volatile bool test_is_running = false;
volatile uint32_t test_pulse_fall_time_us = 0;
volatile uint32_t test_last_pulse_width_ms = 0;
volatile bool test_pulse_received = false;

uint32_t test_start_millis = 0;
uint32_t pulse1_width_ms = 0;
uint32_t pulse2_width_ms = 0;
uint32_t measured_pulse_width = 0;
uint32_t calculated_debounce = 0;

void IRAM_ATTR onTestPulseChange()
{
  int state = digitalRead(PULSE_PIN);
  uint32_t now_us = micros();
  if (state == LOW)
  {
    // תחילת פולס (מעבר ל-LOW)
    test_pulse_fall_time_us = now_us;
  }
  else
  {
    // סיום פולס (חזרה ל-HIGH)
    if (test_pulse_fall_time_us > 0)
    {
      uint32_t diff_us = now_us - test_pulse_fall_time_us;
      test_pulse_fall_time_us = 0;
      uint32_t diff_ms = diff_us / 1000;
      // סינון רעשים קיצוניים (פולס של מונה חשמל לרוב בין 15ms ל-2000ms)
      if (diff_ms >= 15 && diff_ms <= 2000)
      {
        if (!test_pulse_received)
        {
          test_last_pulse_width_ms = diff_ms;
          test_pulse_received = true;
        }
      }
    }
  }
}

void handleStartTest()
{
  Serial.println("\n[TEST] User initiated pulse check & measurement...");
  test_pulse_fall_time_us = 0;
  test_last_pulse_width_ms = 0;
  test_pulse_received = false;
  pulse1_width_ms = 0;
  pulse2_width_ms = 0;
  measured_pulse_width = 0;
  calculated_debounce = 0;
  test_start_millis = millis();
  test_state = PULSE_TEST_RUNNING;
  test_is_running = true;

  attachInterrupt(digitalPinToInterrupt(PULSE_PIN), onTestPulseChange, CHANGE);
  server.send(200, "application/json", "{\"status\":\"running\"}");
}

void handleTestStatus()
{
  // בדיקת פסק זמן של 120 שניות (2 דקות)
  if (test_is_running && (millis() - test_start_millis >= 120000))
  {
    test_state = PULSE_TEST_FAILED;
    test_is_running = false;
    detachInterrupt(digitalPinToInterrupt(PULSE_PIN));
    Serial.println("[TEST] Status check: Test timed out after 2 minutes (120 seconds).");
  }

  if (test_state == PULSE_TEST_SUCCESS)
  {
    String json = "{\"status\":\"success\",\"pulse_width\":" + String(measured_pulse_width) + ",\"debounce\":" + String(calculated_debounce) + "}";
    server.send(200, "application/json", json);
  }
  else if (test_state == PULSE_TEST_FAILED)
  {
    server.send(200, "application/json", "{\"status\":\"failed\"}");
  }
  else if (test_state == PULSE_TEST_RUNNING)
  {
    uint32_t elapsed = (millis() - test_start_millis) / 1000;
    int remaining = 120 - (int)elapsed;
    if (remaining < 0) remaining = 0;
    String json = "{\"status\":\"running\",\"remaining\":" + String(remaining) + "}";
    server.send(200, "application/json", json);
  }
  else
  {
    server.send(200, "application/json", "{\"status\":\"idle\"}");
  }
}

void handleStopTest()
{
  test_is_running = false;
  test_state = PULSE_TEST_IDLE;
  detachInterrupt(digitalPinToInterrupt(PULSE_PIN));
  Serial.println("[TEST] Pulse measurement skipped/stopped by user.");
  server.send(200, "application/json", "{\"status\":\"stopped\"}");
}

void handleSave()
{
  String ssid = server.arg("ssid").substring(0, 32);
  String pass = server.arg("pass").substring(0, 63);

  int imp = server.arg("imp").toInt();
  if (imp <= 0 || imp > 30000)
    imp = 100;

  float start_kwh = server.arg("start_kwh").toFloat();
  if (start_kwh < 0)
    start_kwh = 0.0f;

  int debounce = server.arg("debounce").toInt();
  if (debounce <= 0 && calculated_debounce > 0)
    debounce = calculated_debounce;
  if (debounce < 10 || debounce > 2000)
    debounce = 80;

  // דריכת פסיקת החומרה מיד ברגע הלחיצה - ספירת פולסים מיידית ברקע!
  detachInterrupt(digitalPinToInterrupt(PULSE_PIN));
  debounce_time_ms = (uint32_t)debounce;
  pulse_count = 0;
  enablePulseInterrupt();
  Serial.println("\n[SETUP] Pulse interrupt ARMED immediately! Counting pulses in background...");

  // קליטת הנתונים החדשים, חיתוך אורך מקסימלי וניקוי תווים מסוכנים ל-JSON
  String meter_name = server.arg("meter_name").substring(0, 50);
  meter_name.replace("\"", ""); // הסרת מירכאות כפולות
  meter_name.replace("\\", ""); // הסרת לוכסן הפוך

  String customer_email = server.arg("customer_email").substring(0, 100);
  customer_email.replace("\"", "");
  customer_email.replace("\\", "");

  Serial.println("[SETUP] Form submitted successfully!");
  Serial.printf("[SETUP] Received Meter Name: %s\n", meter_name.c_str());
  Serial.printf("[SETUP] Received Email: %s\n", customer_email.c_str());
  Serial.printf("[SETUP] Saved Debounce: %d ms\n", debounce);

  prefs.begin("power_meter", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.putUShort("imp_kwh", (uint16_t)imp);
  prefs.putFloat("start_kwh", start_kwh);
  prefs.putUShort("debounce", (uint16_t)debounce);

  // שמירת שם המונה והמייל
  prefs.putString("meter_name", meter_name);
  prefs.putString("email", customer_email);

  prefs.putULong("pulses", 0);
  prefs.putBool("need_attr_sync", true);
  prefs.end();

  String html = R"rawliteral(
<!DOCTYPE html>
<html lang="he" dir="rtl">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>ההגדרות נשמרו</title>
  <style>
    * { box-sizing: border-box; }
    body { font-family: system-ui, -apple-system, sans-serif; background: #f0f2f5; display: flex; justify-content: center; align-items: center; min-height: 100vh; margin: 0; padding: 15px; color: #212529; }
    .card { background: white; padding: 30px 25px; border-radius: 12px; box-shadow: 0 4px 15px rgba(0,0,0,0.1); width: 100%; max-width: 340px; text-align: center; }
    .icon-svg { width: 56px; height: 56px; margin: 0 auto 15px auto; display: block; }
    h2 { margin: 0 0 10px 0; color: #198754; font-size: 20px; }
    p { margin: 0; color: #6c757d; font-size: 14px; line-height: 1.5; }
  </style>
</head>
<body>
  <div class="card">
    <svg class="icon-svg" viewBox="0 0 52 52">
      <circle cx="26" cy="26" r="23" stroke="#198754" stroke-width="3" fill="#e8f5e9"/>
      <path d="M14 27 l8 8 l16 -16" stroke="#198754" stroke-width="3.5" fill="none" stroke-linecap="round" stroke-linejoin="round"/>
    </svg>
    <h2>הנתונים נשמרו בהצלחה!</h2>
    <p>המכשיר מאתחל ומתחבר לרשת...</p>
  </div>
</body>
</html>
)rawliteral";
  server.send(200, "text/html; charset=utf-8", html);
  
  // השהיה של 2 שניות להצגת דף האישור - פסיקת הפולסים פועלת וסופרת ברקע
  delay(2000);

  // גיבוי כל פולס שנקלט בזמן ההשהיה אל זיכרון ה-Flash לפני האתחול
  if (pulse_count > 0)
  {
    prefs.begin("power_meter", false);
    prefs.putULong("pulses", pulse_count);
    prefs.end();
    Serial.printf("[SETUP] Preserved %lu pulse(s) captured during confirmation delay!\n", (unsigned long)pulse_count);
  }

  ESP.restart();
}

void handleRoot()
{
  prefs.begin("power_meter", true);
  String cur_ssid = prefs.getString("ssid", "");
  String cur_pass = prefs.getString("pass", "");
  uint16_t cur_imp = prefs.getUShort("imp_kwh", 100);
  float cur_start_kwh = prefs.getFloat("start_kwh", 0.0f);
  uint16_t cur_debounce = (calculated_debounce > 0) ? (uint16_t)calculated_debounce : prefs.getUShort("debounce", 80);
  String cur_meter_name = prefs.getString("meter_name", "");
  String cur_email = prefs.getString("email", "");
  prefs.end();

  String page = FPSTR(config_html);
  page.replace("%SSID%", cur_ssid);
  page.replace("%PASS%", cur_pass);
  page.replace("%IMP%", String(cur_imp));
  page.replace("%START_KWH%", String(cur_start_kwh, 2));
  page.replace("%DEBOUNCE%", String(cur_debounce));
  page.replace("%METER_NAME%", cur_meter_name);
  page.replace("%EMAIL%", cur_email);

  server.send(200, "text/html", page);
}

void startSetupPortal()
{
  Serial.println("\n[SETUP] Starting configuration portal: SmartMeter-Setup");
  disablePulseInterrupt();
  detachInterrupt(digitalPinToInterrupt(PULSE_PIN));
  test_is_running = false;
  test_state = PULSE_TEST_IDLE;
  pinMode(PULSE_PIN, INPUT_PULLUP);

  WiFi.mode(WIFI_AP);
  WiFi.softAP("SmartMeter-Setup", SECRET_METER_AP_PASS); // סיסמה זמנית להגנה על הגישה

  // הפעלת שרת DNS עבור Captive Portal (מנתב את כל בקשות הדומיינים ל-IP של הבקר)
  dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());

  server.on("/", HTTP_GET, handleRoot);
  server.on("/hotspot-detect.html", HTTP_GET, handleRoot); // תמיכה ישירה במכשירי Apple
  server.on("/generate_204", HTTP_GET, handleRoot);        // תמיכה ישירה במכשירי Android
  server.on("/start-test", handleStartTest);
  server.on("/stop-test", handleStopTest);
  server.on("/test-status", HTTP_GET, handleTestStatus);
  server.on("/save", HTTP_POST, handleSave);

  // הפניה אוטומטית של כל שאר הבקשות ל-Captive Portal (302 Redirect)
  server.onNotFound([]() {
    server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
    server.send(302, "text/plain", "");
  });

  server.begin();

  Serial.println("[SETUP] Portal started successfully with Captive Portal enabled.");
  Serial.print("[SETUP] Connect to AP 'SmartMeter-Setup' and browse to: http://");
  Serial.println(WiFi.softAPIP());

  unsigned long previousMillis = 0;
  bool ledState = LOW;

  while (true)
  {
    dnsServer.processNextRequest(); // עיבוד בקשות DNS
    server.handleClient();          // טיפול בבקשות HTTP לדף ההגדרות

    // לוגיקת בדיקת פולסים כאשר הבדיקה פעילה
    if (test_is_running)
    {
      if (test_pulse_received)
      {
        uint32_t w = test_last_pulse_width_ms;
        test_pulse_received = false;
        Serial.printf("[TEST] Detected pulse width: %lu ms\n", w);

        if (pulse1_width_ms == 0)
        {
          pulse1_width_ms = w;
          Serial.printf("[TEST] Pulse 1 recorded: %lu ms. Waiting for pulse 2...\n", pulse1_width_ms);
        }
        else
        {
          pulse2_width_ms = w;
          uint32_t diff = (pulse1_width_ms > pulse2_width_ms) ? 
                          (pulse1_width_ms - pulse2_width_ms) : 
                          (pulse2_width_ms - pulse1_width_ms);

          uint32_t max_allowed_diff = (pulse1_width_ms * 20) / 100;
          if (max_allowed_diff < 15) max_allowed_diff = 15;

          Serial.printf("[TEST] Pulse 2: %lu ms (diff: %lu ms, allowed: %lu ms)\n", 
                        pulse2_width_ms, diff, max_allowed_diff);

          if (diff <= max_allowed_diff)
          {
            measured_pulse_width = (pulse1_width_ms + pulse2_width_ms) / 2;
            calculated_debounce = measured_pulse_width + 30; // 30ms מעל אורך הפולס שנמדד
            test_state = PULSE_TEST_SUCCESS;
            test_is_running = false;
            detachInterrupt(digitalPinToInterrupt(PULSE_PIN));
            Serial.printf("[TEST] SUCCESS! Pulse width: %lu ms, Calculated debounce: %lu ms\n", 
                          measured_pulse_width, calculated_debounce);
          }
          else
          {
            Serial.println("[TEST] Pulses difference too large. Waiting for next pulse...");
            pulse1_width_ms = pulse2_width_ms;
          }
        }
      }

      if (millis() - test_start_millis >= 120000)
      {
        test_state = PULSE_TEST_FAILED;
        test_is_running = false;
        detachInterrupt(digitalPinToInterrupt(PULSE_PIN));
        Serial.println("[TEST] Timeout reached (120s / 2m). No 2 matching consecutive pulses detected.");
      }
    }

    // מנגנון הבהוב - מחליף את מצב הלד כל חצי שניה (500ms)
    unsigned long currentMillis = millis();
    if (currentMillis - previousMillis >= 500)
    {
      previousMillis = currentMillis;
      ledState = !ledState;
      digitalWrite(LED_PIN, ledState);
    }

    delay(5);
  }
}

bool loadConfiguration(String &ssid, String &pass)
{
  prefs.begin("power_meter", true);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");

  if (ssid.length() == 0)
  {
    prefs.end();
    return false;
  }

  pulses_per_kwh_rtc = prefs.getUShort("imp_kwh", 100);
  initial_kwh_rtc = prefs.getFloat("start_kwh", 0.0f);
  debounce_time_ms = prefs.getUShort("debounce", 80); // טעינת זמן הסינון
  pulse_count = prefs.getULong("pulses", 0);
  prefs.end();

  last_hourly_pulse_count = pulse_count;
  return true;
}

// קבלת הזמן הנוכחי משעון ה-RTC בשניות
uint32_t getRtcSeconds()
{
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (uint32_t)tv.tv_sec;
}

String getMacAddress()
{
  String mac = WiFi.macAddress();
  return mac;
}

// שידור שעתי וגיבוי לפלאש
void sendHourlyData()
{
  // 1. שמירה לפלאש אך ורק ברגע זה - לפני השידור
  prefs.begin("power_meter", false);
  prefs.putULong("pulses", pulse_count);
  prefs.end();
  Serial.printf("[FLASH] Saved pulse count: %lu\n", (unsigned long)pulse_count);

  last_sync_epoch_sec = getRtcSeconds();

  String ssid, pass, tb_token;
  prefs.begin("power_meter", true);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  tb_token = prefs.getString("tb_token", ""); // קוראים את הטוקן מהפלאש
  prefs.end();

  WiFi.mode(WIFI_STA);
  
  bool fast_connected = false;
  
  // ניסיון התחברות מהירה (Fast Connect)
  if (rtc_wifi_valid)
  {
    Serial.println("[WIFI] Attempting FAST connection using RTC data...");
    WiFi.config(IPAddress(rtc_ip), IPAddress(rtc_gw), IPAddress(rtc_sn));
    WiFi.begin(ssid.c_str(), pass.c_str(), rtc_channel, rtc_bssid);
    
    uint32_t fast_start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - fast_start < 800)
    {
      delay(10);
    }
    
    if (WiFi.status() == WL_CONNECTED)
    {
      Serial.printf("[WIFI] FAST connected in %lu ms!\n", millis() - fast_start);
      fast_connected = true;
    }
    else
    {
      Serial.println("[WIFI] FAST connect failed. Falling back to STANDARD connection...");
      WiFi.disconnect();
      delay(50);
      rtc_wifi_valid = false; // פסילת הנתונים השמורים כיוון שהם לא תקפים יותר
    }
  }

  // התחברות רגילה (Fallback) במקרה שהמהירה נכשלה או שאין נתונים
  if (!fast_connected)
  {
    WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE); // איפוס הגדרות IP ל-DHCP
    WiFi.begin(ssid.c_str(), pass.c_str());
    
    Serial.print("[WIFI] Connecting (Standard).");
    uint32_t start_time = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start_time < 12000)
    {
      delay(100);
      Serial.print(".");
    }
    Serial.println();
    
    if (WiFi.status() == WL_CONNECTED)
    {
      Serial.printf("[WIFI] STANDARD connected in %lu ms.\n", millis() - start_time);
      // שמירת הנתונים לניסיון המהיר הבא
      rtc_ip = (uint32_t)WiFi.localIP();
      rtc_gw = (uint32_t)WiFi.gatewayIP();
      rtc_sn = (uint32_t)WiFi.subnetMask();
      rtc_channel = WiFi.channel();
      memcpy(rtc_bssid, WiFi.BSSID(), 6);
      rtc_wifi_valid = true;
      Serial.println("[WIFI] Saved network params to RTC for next fast connect.");
    }
  }

  if (WiFi.status() == WL_CONNECTED)
  {
    espClient.setInsecure();                 // מאפשר חיבור מוצפן ללא בדיקת תעודת SSL קפדנית
    mqttClient.setServer(mqtt_server, 8883); // מעבר לפורט MQTTS מאובטח

    // ניסיון חיבור לשרת (משתמשים בטוקן שנשמר בזיכרון, או ב-MAC כגיבוי חירום)
    String active_token = (tb_token != "") ? tb_token : getMacAddress();
    if (mqttClient.connect("SmartMeter_ESP32", active_token.c_str(), NULL))
    {
      uint32_t current_pulses = pulse_count;
      uint32_t hourly_pulses = current_pulses - last_hourly_pulse_count;
      float total_kwh = initial_kwh_rtc + ((float)current_pulses / (float)pulses_per_kwh_rtc);
      float avg_power_watts = ((float)hourly_pulses * 1000.0f) / (float)pulses_per_kwh_rtc;

      // בניית מחרוזת JSON ל-ThingsBoard
      String payload = "{";
      payload += "\"total_kwh\":";
      payload += total_kwh;
      payload += ",";
      payload += "\"avg_power_watts\":";
      payload += avg_power_watts;

      // אם יש התראת ניתוק מתח, נוסיף אותה לטלמטריה
      if (pending_power_loss_alert)
      {
        payload += ",\"alert\":\"power_loss_detected\"";
        pending_power_loss_alert = false;
      }
      payload += "}";

      // שידור הנתונים
      mqttClient.publish("v1/devices/me/telemetry", payload.c_str());
      uint32_t flush_time = millis();
      while (millis() - flush_time < 500)
      {
        mqttClient.loop();
        delay(10);
      }
      last_hourly_pulse_count = current_pulses;

      Serial.printf("[ThingsBoard] Success. Total: %.3f kWh, Avg Power: %.0f W\n", total_kwh, avg_power_watts);

      mqttClient.disconnect();
    }
    else
    {
      Serial.print("[ThingsBoard] Failed to connect, rc=");
      Serial.println(mqttClient.state());
    }
  }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

void prepareDeepSleep()
{
  disablePulseInterrupt();

  // הגנה: המתנה לשחרור כפתור האיפוס אם הוא עדיין לחוץ
  while (digitalRead(RESET_BUTTON) == LOW)
  {
    delay(10);
  }

  // הגנה: המתנה לסיום הפולס הפיזי אם הקו עדיין ב-LOW
  uint32_t settle_start = millis();
  while (digitalRead(PULSE_PIN) == LOW && millis() - settle_start < 200)
  {
    delay(5);
  }

  // חישוב הזמן האמיתי שנותר עד תום השעה
  uint32_t now_sec = getRtcSeconds();
  uint32_t elapsed_sec = (now_sec >= last_sync_epoch_sec) ? (now_sec - last_sync_epoch_sec) : TIME_TO_SLEEP_SEC;
  uint64_t remaining_us = 1000000ULL;

  if (elapsed_sec < TIME_TO_SLEEP_SEC)
  {
    remaining_us = (uint64_t)(TIME_TO_SLEEP_SEC - elapsed_sec) * 1000000ULL;
  }
  Serial.printf("[SLEEP] Entering deep sleep. Waking up in %llu seconds, on pulse, or on button press...\n", remaining_us / 1000000ULL);

  // 1. התעוררות מפולס המונה
  esp_sleep_enable_ext0_wakeup(PULSE_PIN, 0);

  // 2. התעוררות מכפתור האיפוס (GPIO 0)
  esp_sleep_enable_ext1_wakeup(1ULL << RESET_BUTTON, ESP_EXT1_WAKEUP_ALL_LOW);

  // 3. התעוררות מטיימר שעה
  esp_sleep_enable_timer_wakeup(remaining_us);

  Serial.flush();
  esp_deep_sleep_start();
}

void performProvisioningAndUserSetup(String ssid, String pass)
{
  Serial.println("\n[PROVISION] Starting auto-provisioning process...");

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());

  Serial.print("[PROVISION] Connecting to WiFi");
  uint32_t start_time = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start_time < 12000)
  {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED)
  {
    Serial.println("[PROVISION] WiFi connected successfully!");
    String mac = getMacAddress();
    espClient.setInsecure();                 // מאפשר חיבור מוצפן ללא בדיקת תעודת SSL קפדנית
    mqttClient.setServer(mqtt_server, 8883); // מעבר לפורט MQTTS מאובטח
    // הגדרת הפונקציה שתופסת את התשובה מהשרת
    provisioned_token = "";
    token_received = false;
    mqttClient.setCallback(mqttProvisionCallback);

    // 1. שליחת בקשת הקצאה (Provisioning)
    Serial.println("[PROVISION] Attempting MQTT connection for provisioning...");
    if (mqttClient.connect("ProvisioningClient", "provision", ""))
    {
      Serial.println("[PROVISION] Connected! Subscribing to /provision/response...");
      mqttClient.subscribe("/provision/response");

      // שים לב: הסרנו את האובייקט שמכריח שימוש ב-MAC, כדי שהשרת ייצר טוקן בעצמו
      String provPayload = "{\"deviceName\":\"" + mac + "\",\"provisionDeviceKey\":\"" + String(provision_key) + "\",\"provisionDeviceSecret\":\"" + String(provision_secret) + "\"}";

      mqttClient.publish("/provision/request", provPayload.c_str());
      Serial.println("[PROVISION] Provision request sent. Waiting for secure token...");

      // ממתינים עד שהטוקן יתקבל מהשרת (עד 5 שניות)
      uint32_t wait_start = millis();
      while (!token_received && millis() - wait_start < 5000)
      {
        mqttClient.loop();
        delay(10);
      }
      mqttClient.disconnect();
    }
    else
    {
      Serial.print("[PROVISION] FAILED to connect to MQTT for provisioning! rc=");
      Serial.println(mqttClient.state());
    }

    delay(1000);

    // בדיקה האם באמת קיבלנו טוקן
    if (token_received && provisioned_token != "")
    {
      Serial.println("\n[PROVISION] Success! New Secure Token is: " + provisioned_token);

      // שמירת הטוקן החדש בזיכרון ה-Flash לתמיד
      prefs.begin("power_meter", false);
      prefs.putString("tb_token", provisioned_token); // שומרים בשם "tb_token"
      String email = prefs.getString("email", "");
      String meter_name = prefs.getString("meter_name", "");
      float start_kwh = prefs.getFloat("start_kwh", 0.0f);
      prefs.end();

      // 2. שליחת פרטי הלקוח ל-Attributes בעזרת הטוקן החדש שקיבלנו!
      Serial.println("[PROVISION] Attempting to connect to send attributes with New Token...");
      if (mqttClient.connect("SmartMeter_ESP32", provisioned_token.c_str(), NULL))
      {
        String attrPayload = "{\"email\":\"" + email + "\",\"label\":\"" + meter_name + "\", \"last_month_read\":" + String(start_kwh) + "}";
        Serial.println("[PROVISION] Sending Attributes Payload: " + attrPayload);

        mqttClient.publish("v1/devices/me/attributes", attrPayload.c_str());
        Serial.println("[PROVISION] Customer Attributes sent to ThingsBoard successfully.");

        delay(1000);
        mqttClient.disconnect();

        // מסמנים שההקצאה בוצעה בהצלחה
        prefs.begin("power_meter", false);
        prefs.putBool("is_provisioned", true);
        prefs.end();
        Serial.println("[PROVISION] Setup complete.");
      }
      else
      {
        Serial.print("[PROVISION] FAILED to connect with new token! rc=");
        Serial.println(mqttClient.state());
      }
    }
    else
    {
      Serial.println("\n[PROVISION] Error: Did not receive token from server. Check Keys or if device already exists.");
    }
  }
  else
  {
    Serial.println("[PROVISION] FAILED to connect to WiFi! Skipping provisioning.");
  }
  WiFi.disconnect(true);
}

void syncNewAttributes()
{
  Serial.println("[SYNC] Syncing new attributes to ThingsBoard...");
  String ssid, pass, tb_token, email, meter_name;
  float start_kwh;

  prefs.begin("power_meter", true);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  tb_token = prefs.getString("tb_token", "");
  email = prefs.getString("email", "");
  meter_name = prefs.getString("meter_name", "");
  start_kwh = prefs.getFloat("start_kwh", 0.0f);
  prefs.end();

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());

  uint32_t start_time = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start_time < 12000)
  {
    delay(100);
  }

  if (WiFi.status() == WL_CONNECTED)
  {
    espClient.setInsecure();
    mqttClient.setServer(mqtt_server, 8883);

    if (mqttClient.connect("SmartMeter_ESP32", tb_token.c_str(), NULL))
    {
      String attrPayload = "{\"email\":\"" + email + "\",\"label\":\"" + meter_name + "\", \"last_month_read\":" + String(start_kwh) + "}";
      mqttClient.publish("v1/devices/me/attributes", attrPayload.c_str());

      delay(500);
      mqttClient.disconnect();
      Serial.println("[SYNC] Attributes updated successfully.");

      // איפוס הדגל כדי לא לשדר שוב בהדלקות הבאות
      prefs.begin("power_meter", false);
      prefs.putBool("need_attr_sync", false);
      prefs.end();
    }
  }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

void setup()
{
  Serial.begin(115200);
  mqttClient.setBufferSize(512); // הגדלת הבאפר לקליטת תגובות JSON ארוכות
  delay(100);

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  pinMode(RESET_BUTTON, INPUT_PULLUP);
  pinMode(PULSE_PIN, INPUT_PULLUP);

  esp_sleep_wakeup_cause_t wakeup_reason = esp_sleep_get_wakeup_cause();

  // --- תוספת לדיבאגינג: סיבת ההתעוררות ---
  Serial.println("\n=================================");
  Serial.printf("[SYSTEM] Woke up! Reason: %d\n", wakeup_reason);
  Serial.println("=================================");

  String ssid, pass;

  // 1. כניסה יזומה להגדרות או איפוס יצרן (באמצעות כפתור)
  // בודקים האם הבקר התעורר מ-EXT1 (כפתור משינה) או שהכפתור לחוץ כעת פיזית
  bool button_triggered = (wakeup_reason == ESP_SLEEP_WAKEUP_EXT1) || (digitalRead(RESET_BUTTON) == LOW);

  if (button_triggered)
  {
    Serial.println("[SYSTEM] Button pressed! Hold for 3 seconds for Full Factory Reset...");
    digitalWrite(LED_PIN, HIGH); // הדלקת לד כאינדיקציה לזיהוי הלחיצה
    uint32_t press_start = millis();
    bool full_factory_reset = false;

    // ממתינים לראות כמה זמן הכפתור מוחזק למטה
    while (digitalRead(RESET_BUTTON) == LOW)
    {
      if (millis() - press_start >= 3000)
      {
        full_factory_reset = true;
        break; // יציאה מהלולאה אחרי 3 שניות
      }
      delay(10);
    }

    if (full_factory_reset)
    {
      Serial.println("\n[SYSTEM] FULL FACTORY RESET TRIGGERED! Wiping ALL memory...");
      prefs.begin("power_meter", false);
      prefs.clear(); // מחיקה מוחלטת כולל הטוקן
      prefs.end();

      // הבהוב מהיר בלד לאישור המחיקה המלאה
      for (int i = 0; i < 8; i++)
      {
        digitalWrite(LED_PIN, HIGH);
        delay(80);
        digitalWrite(LED_PIN, LOW);
        delay(80);
      }

      // הגנה קריטית: המתנה לשחרור הכפתור כדי שהבקר לא יאתחל למצב Bootloader Flashing
      while (digitalRead(RESET_BUTTON) == LOW)
      {
        delay(10);
      }

      Serial.println("[SYSTEM] All memory wiped. Restarting to provision as new...\n");
      delay(500);
      ESP.restart();
    }
    else
    {
      // לחיצה קצרה (פחות מ-3 שניות) - פתיחת פורטל תוך שמירת הנתונים הקיימים (לטעינה מראש בטופס)
      Serial.println("\n[SYSTEM] SHORT PRESS: Starting Setup Portal (keeping existing settings)...");
      digitalWrite(LED_PIN, LOW);

      // ממתינים לשחרור הכפתור לפני פתיחת הפורטל
      while (digitalRead(RESET_BUTTON) == LOW)
      {
        delay(10);
      }

      startSetupPortal();
    }
  }

  // 2. הדלקה ראשונית (מניתוק מתח או ריסטארט אחרי הגדרות)
  if (wakeup_reason == ESP_SLEEP_WAKEUP_UNDEFINED)
  {
    Serial.println("[BOOT] Power-on or Reset detected. Loading configuration...");
    if (!loadConfiguration(ssid, pass))
    {
      Serial.println("[BOOT] Configuration empty. Starting setup portal...");
      startSetupPortal();
    }
    else
    {
      // דריכת פסיקת החומרה מיד עם טעינת ההגדרות - ספירת פולסים מיידית גם בזמן ההתחברות ל-WiFi וה-Provisioning!
      enablePulseInterrupt();
      Serial.printf("[BOOT] Pulse interrupt armed immediately! Initial pulses: %lu\n", (unsigned long)pulse_count);

      Serial.println("[BOOT] Configuration loaded successfully. Checking provisioning...");

      prefs.begin("power_meter", true);
      bool is_provisioned = prefs.getBool("is_provisioned", false);
      bool need_attr_sync = prefs.getBool("need_attr_sync", false);
      prefs.end();

      if (!is_provisioned)
      {
        // מכשיר שעבר לחיצה ארוכה (או חדש לגמרי) - דורש הקצאה מלאה מול השרת
        performProvisioningAndUserSetup(ssid, pass);

        prefs.begin("power_meter", true);
        is_provisioned = prefs.getBool("is_provisioned", false);
        prefs.end();

        if (!is_provisioned)
        {
          Serial.println("[BOOT] Provisioning failed! Halting system with rapid LED blink...");
          Serial.println("[BOOT] Press the button to open the setup portal and try again.");
          // לולאה אינסופית שעוצרת את המשך פעולת הבקר ומהבהבת במהירות בנורה
          while (true)
          {
            digitalWrite(LED_PIN, HIGH);
            delay(100);
            digitalWrite(LED_PIN, LOW);
            delay(100);

            // האזנה לכפתור בזמן השגיאה כדי לאפשר חילוץ ותיקון הגדרות
            if (digitalRead(RESET_BUTTON) == LOW)
            {
              Serial.println("\n[SYSTEM] Button pressed during error state. Opening Setup Portal...");
              digitalWrite(LED_PIN, LOW); // כיבוי הלד
              while (digitalRead(RESET_BUTTON) == LOW)
              {
                delay(10); // המתנה לשחרור הכפתור
              }
              startSetupPortal();
            }
          }
        }
      }
      else if (need_attr_sync)
      {
        // מכשיר שעבר לחיצה קצרה - מדלג על Provisioning ומשדר רק את השיוך החדש עם הטוקן הקיים
        syncNewAttributes();
      }

      Serial.println("[BOOT] Startup sequence complete. Starting normal operation.");
      pending_power_loss_alert = true;
      last_sync_epoch_sec = getRtcSeconds();
      enablePulseInterrupt();
      sendHourlyData(); // שידור נתונים ראשוני
    }
  }

  // 3. התעוררות עקב פולס פיזי מהמונה
  else if (wakeup_reason == ESP_SLEEP_WAKEUP_EXT0)
  {
    enablePulseInterrupt(); // דריכת הפסיקה לפני ההמתנה כדי לא לפספס פולסים עוקבים
    pulse_count++;
    digitalWrite(LED_PIN, HIGH);

    // חישוב והדפסת נתוני המונה בזמן אמת
    float current_total_kwh = initial_kwh_rtc + ((float)pulse_count / (float)pulses_per_kwh_rtc);
    Serial.printf("\n[PULSE DETECTED] -> Pulses: %lu | Total: %.3f kWh\n",
                  (unsigned long)pulse_count,
                  current_total_kwh);
    Serial.flush();

    uint32_t settle_start = millis();
    while (digitalRead(PULSE_PIN) == LOW && millis() - settle_start < 200)
    {
      delay(5);
    }

    // איפוס חלון הסינון לאחר שהרעש הפיזי הסתיים בפועל
    last_isr_millis = millis();

    delay(100);
    digitalWrite(LED_PIN, LOW);
    delay(30);

    // בדיקה האם חלפה שעה מלאה
    uint32_t now_sec = getRtcSeconds();
    if (now_sec - last_sync_epoch_sec >= TIME_TO_SLEEP_SEC)
    {
      sendHourlyData();
    }
  }

  // 4. התעוררות מטיימר שעה מלאה
  else if (wakeup_reason == ESP_SLEEP_WAKEUP_TIMER)
  {
    Serial.println("\n[TIMER] Hourly wakeup triggered. Initiating data transmission...");
    enablePulseInterrupt();
    sendHourlyData();
  }

  // חזרה מידית לשינה עמוקה
  prepareDeepSleep();
}

void loop()
{
}