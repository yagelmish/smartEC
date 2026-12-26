

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <PubSubClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <esp_sleep.h>
#include <sys/time.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include "driver/gpio.h"
#include "secrets.h"

// ==============================================================================
// הגדרת הדפסות Serial (Serial Debug)
// ==============================================================================
// כבוי כעת (ללא הדפסות ל-USB Serial וללא שידור לוגים לבקר ה-Logger)
// להפעלה מחדש לצורכי דיבאגינג / לוגר: הסר את ההערה מהשורה הבאה
// #define ENABLE_SERIAL_DEBUG

#ifndef ENABLE_SERIAL_DEBUG
struct NullSerial
{
  template <typename... Args>
  void begin(Args...) {}
  template <typename... Args>
  void print(Args...) {}
  template <typename... Args>
  void println(Args...) {}
  template <typename... Args>
  void printf(Args...) {}
  void flush() {}
};
#define Serial DummySerial
static NullSerial DummySerial;
#endif

const char *mqtt_server = SECRET_MQTT_SERVER;

const char *provision_key = SECRET_PROVISION_KEY;
const char *provision_secret = SECRET_PROVISION_SECRET;

WiFiClientSecure espClient;
PubSubClient mqttClient(espClient);

#define PULSE_PIN GPIO_NUM_4
#define RESET_BUTTON 9
#define MANUAL_TX_PIN GPIO_NUM_5
#define LED_PIN 8
#define BATTERY_ADC_PIN GPIO_NUM_0      // פין דגימת מתח סוללה (ADC1_CH0)
#define VOLTAGE_DIVIDER_RATIO 2.0f      // יחס מחלק המתח (שני נגדי 1M: R1=1M, R2=1M -> (1M+1M)/1M = 2.0)
#define BATTERY_CALIBRATION_FACTOR 1.0f // מקדם כיול לדיוק מירבי (ברירת מחדל 1.0)

// עוצמת שידור Wi-Fi מיוצבת למניעת נפילות מתח ברגולטור הזעיר של ESP32-C3 Super Mini
#define C3_WIFI_TX_POWER WIFI_POWER_8_5dBm

#ifndef SECRET_ADMIN_RESET_PASS
#define SECRET_ADMIN_RESET_PASS "SmartEC@Admin"
#endif

#define DRD_WINDOW_MS 3000UL             // חלון 3 שניות (נורה דולקת קבוע) לזיהוי לחיצה כפולה על RST לכניסה לפורטל
#define PORTAL_TIMEOUT_MS 300000UL       // הגנת סוללה: סגירה אוטומטית של הפורטל אחרי 5 דקות ללא פעילות (במונה מוגדר)
#define WIFI_ERR_BLINK_LIMIT_MS 120000UL // הגנת סוללה: הגבלת הבהוב שגיאת Wi-Fi ל-2 דקות במכשיר שכבר הוקצה
#define SMARTEC_DASHBOARD_URL "https://smartecdashboard.vercel.app/"

// ==============================================================================
// תיעוד מצב פעולה נוכחי + הוראות חזרה ללוגיקה המקורית ([LEGACY_BATCH_MODE])
// ==============================================================================
// מצב פעיל כעת (מצב פשוט - Simple Daily Mode):
//   - כל שעה (TIME_TO_SLEEP_SEC): שמירת pulse_count לזיכרון ה-Flash ללא הפעלת Wi-Fi.
//   - כל 24 שעות (DAILY_TX_INTERVAL_SEC): שידור JSON פשוט ל-ThingsBoard הכולל:
//     total_kwh, battery_voltage, ובמקרה של עלייה מנפילת מתח גם alert="power_loss_detected".
//   - במקרה של כשל בשידור השעה ה-24: מתבצע ניסיון נוסף אחד בשעה ה-25; אם גם הוא נכשל,
//     הבקר ממתין 23 שעות נוספות עד לשידור היומי הבא (למניעת פריקת סוללה בתקלות רשת ממושכות).
//   - ללא אגירת רשומות HourlyRecord ב-RTC וללא סנכרון NTP (ThingsBoard חותם זמן בשרת).
//   - לחיצה על כפתור שידור ידני (GPIO 5): משדרת מיד ללא איפוס מונה ה-24 שעות.
//
// כדי לחזור ללוגיקה המקורית (רשומות שעתיות ב-RTC + שידור מרוכז כל 12 שעות + NTP):
//   חפש בקובץ זה את כל הבלוקים המסומנים ב-[LEGACY_BATCH_MODE] ובצע 5 צעדים:
//   1. בחלק ההגדרות (למטה): הכנס להערה את DAILY_TX_* ו-hourly_save_count, והסר הערה
//      מ-BATCH_TX_*, MAX_HOURLY_RECORDS, struct HourlyRecord ומשתני rtc_records.
//   2. בפונקציה syncNtpTime(): הסר את ההערה העוטפת.
//   3. בפונקציה sendHourlyData(): הסר את ההערה העוטפת והכנס להערה את sendDailyOrManualData().
//   4. בפונקציות loadConfiguration() ו-setup(): החזר את כל שורות [LEGACY_BATCH_MODE] והכנס להערה
//      את השורות החדשות (hourly_save_count / sendDailyOrManualData).
//   5. צרוב מחדש את הקושחה לבקר.
// ==============================================================================

// ==============================================================================
// 1. הגדרת זמן שמירה לפלאש (השאר רק שורה אחת פעילה):
// ==============================================================================
// הערה להמשך: להגנה גם מפני ניתוק סוללה פיזי ממושך באמצע שעה, ניתן להוסיף בהתעוררות מפולס
// שמירה ל-Flash כל N פולסים (למשל if (pulse_count % 20 == 0) prefs.putULong("pulses", pulse_count)).
// לחיצה רגעית/שגויה על RST כבר מוגנת כעת באמצעות גיבוי RTC_NOINIT_ATTR ללא שחיקת Flash.
#define TIME_TO_SLEEP_SEC 3600ULL // מצב רגיל - התעוררות ושמירה לפלאש כל שעה (3600 שניות)
// #define TIME_TO_SLEEP_SEC 30ULL // מצב בדיקה - התעוררות ושמירה לפלאש כל חצי דקה (30 שניות)

// ==============================================================================
// 2. הגדרת מרווח שידור יומי ל-ThingsBoard (השאר רק שורה אחת פעילה):
// ==============================================================================
#define DAILY_TX_INTERVAL_SEC (24 * 3600ULL) // מצב רגיל - שידור לשרת פעם ביום (כל 24 שעות)
// #define DAILY_TX_INTERVAL_SEC (2 * 60ULL) // מצב בדיקה - שידור לשרת כל 2 דקות

// חישוב אוטומטי של כמות המחזורים השעתיים הנדרשת להפעלת שידור יומי (24 במצב רגיל):
#define DAILY_TX_HOURS_TARGET ((DAILY_TX_INTERVAL_SEC / TIME_TO_SLEEP_SEC) > 0 ? (DAILY_TX_INTERVAL_SEC / TIME_TO_SLEEP_SEC) : 1)

/* [LEGACY_BATCH_MODE] - הגדרות אגירת רשומות ושידור מרוכז פעם ב-12 שעות:
#define BATCH_TX_INTERVAL_SEC (12 * 3600ULL) // מצב רגיל - שידור מרוכז פעם ב-12 שעות
// #define BATCH_TX_INTERVAL_SEC (2 * 60ULL) // מצב בדיקה - שידור מרוכז כל 2 דקות

// חישוב אוטומטי של כמות הרשומות הנדרשת להפעלת שידור:
#define BATCH_TX_RECORDS_TARGET ((BATCH_TX_INTERVAL_SEC / TIME_TO_SLEEP_SEC) > 0 ? (BATCH_TX_INTERVAL_SEC / TIME_TO_SLEEP_SEC) : 1)
#define MAX_HOURLY_RECORDS 48 // גודל באפר ה-RTC ל-48 שעות (יומיים שלמים לגיבוי מלא במקרה של תקלות ממושכות)

// ============================================================
// מבנה רשומה שעתית בודדת בזיכרון ה-RTC (16 בתים לרשומה)
// ============================================================
struct HourlyRecord
{
  uint32_t ts_epoch_sec; // חותמת זמן Unix בשניות
  float total_kwh;       // קריאת מונה מצטברת בקוט"ש
  float avg_power_watts; // הספק ממוצע בשעה זו בוואט
  float battery_voltage; // מתח הסוללה שנמדד בשעה זו
};
*/

// ============================================================
// זיכרון RTC - נשמר ברציפות בזמן שינה עמוקה
// ============================================================
RTC_DATA_ATTR volatile uint32_t pulse_count = 0;
RTC_DATA_ATTR uint16_t pulses_per_kwh_rtc = 100;
RTC_DATA_ATTR double initial_kwh_rtc = 0.0;
RTC_DATA_ATTR bool pending_power_loss_alert = false;
RTC_DATA_ATTR uint32_t last_sync_epoch_sec = 0;  // חותמת זמן RTC של השמירה השעתית האחרונה
RTC_DATA_ATTR uint32_t debounce_time_ms = 80;    // זמן סינון רעשים מותאם אישית (ברירת מחדל)
RTC_DATA_ATTR float last_battery_voltage = 0.0f; // מתח סוללה אחרון שנמדד ונשמר בזיכרון RTC
RTC_DATA_ATTR uint16_t hourly_save_count = 0;    // מונה מחזורים שעתיים לשידור יומי (24 = שידור יומי, 25 = ניסיון חוזר יחיד)

// ============================================================
// גיבוי RTC_NOINIT_ATTR להגנה על פולסים בלחיצה שגויה על כפתור RST
// (להבדיל מ-RTC_DATA_ATTR שמאופס ל-0 ע"י קוד האתחול בכל לחיצת RST, אזור NOINIT אינו מאופס)
// ============================================================
struct RtcPulseBackup
{
  uint32_t magic;
  uint32_t pulses;
  uint16_t hourly_count;
  uint16_t power_loss_pending; // 1 = ממתינה התראת נפילת מתח לשידור הבא, 0 = אין התראה ממתינה
  uint32_t checksum;
};

RTC_NOINIT_ATTR RtcPulseBackup rtc_backup;
#define RTC_BACKUP_MAGIC 0x534D4543UL // "SMEC"

static inline __attribute__((always_inline)) uint32_t calcRtcBackupChecksum(uint32_t pulses, uint16_t hourly_count, uint16_t power_loss_pending)
{
  return RTC_BACKUP_MAGIC ^ (pulses * 2654435761UL) ^ ((uint32_t)hourly_count << 16) ^ ((uint32_t)power_loss_pending * 0x1357UL) ^ 0xA5A55A5AUL;
}

static inline __attribute__((always_inline)) void updateRtcBackup()
{
  uint32_t p = pulse_count;
  uint16_t h = hourly_save_count;
  uint16_t pl = pending_power_loss_alert ? 1 : 0;
  rtc_backup.magic = RTC_BACKUP_MAGIC;
  rtc_backup.pulses = p;
  rtc_backup.hourly_count = h;
  rtc_backup.power_loss_pending = pl;
  rtc_backup.checksum = calcRtcBackupChecksum(p, h, pl);
}

static inline bool isRtcBackupValid()
{
  return (rtc_backup.magic == RTC_BACKUP_MAGIC) &&
         (rtc_backup.checksum == calcRtcBackupChecksum(rtc_backup.pulses, rtc_backup.hourly_count, rtc_backup.power_loss_pending));
}

static inline void clearRtcBackup()
{
  rtc_backup.magic = 0;
  rtc_backup.checksum = 0;
}

/* [LEGACY_BATCH_MODE] - משתני RTC עבור אגירת רשומות ושידור מרוכז:
RTC_DATA_ATTR uint32_t last_hourly_pulse_count = 0;
RTC_DATA_ATTR uint32_t last_successful_tx_epoch_sec = 0; // חותמת זמן RTC של השידור המוצלח האחרון (לחישוב מדויק של הספק ממוצע)
RTC_DATA_ATTR HourlyRecord rtc_records[MAX_HOURLY_RECORDS]; // באפר רשומות לשידור מרוכז (לפחות 24 שעות)
RTC_DATA_ATTR uint8_t rtc_records_count = 0;                // מספר הרשומות שנצברו כעת בבאפר
*/

float current_battery_voltage = 0.0f; // מתח סוללה במחזור הפעילות הנוכחי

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
    :root { --bg:#f8fafc; --surface:#ffffff; --surface-muted:#f1f5f9; --border:#e2e8f0; --text:#0f172a; --text-muted:#64748b; --accent:#059669; --accent-hover:#047857; --accent-soft:#ecfdf5; --accent-border:#a7f3d0; --accent-text:#047857; --info-soft:#f0f9ff; --info-border:#bae6fd; --info-text:#0369a1; --danger:#e11d48; --danger-hover:#be123c; --danger-soft:#fff1f2; --danger-border:#fecdd3; --danger-text:#be123c; --ring:rgba(16,185,129,0.4); }
    @media (prefers-color-scheme: dark) {
      :root { --bg:#0b1120; --surface:#111827; --surface-muted:#1e293b; --border:#1f2937; --text:#f8fafc; --text-muted:#94a3b8; --accent-soft:rgba(16,185,129,0.14); --accent-border:rgba(16,185,129,0.3); --accent-text:#6ee7b7; --info-soft:rgba(14,165,233,0.15); --info-border:rgba(14,165,233,0.3); --info-text:#7dd3fc; --danger-soft:rgba(244,63,94,0.12); --danger-border:rgba(244,63,94,0.3); --danger-text:#fda4af; }
      input:not([readonly]):not([type="submit"]):not([type="checkbox"]) { background-color: var(--surface) !important; }
    }
    * { box-sizing: border-box; }
    html, body { background: var(--bg); }
    body { font-family: "Heebo", system-ui, -apple-system, "Segoe UI", Roboto, Arial, sans-serif; display: flex; justify-content: center; align-items: center; min-height: 100vh; margin: 0; padding: 16px; color: var(--text); -webkit-font-smoothing: antialiased; position: relative; overflow-x: hidden; }
    .glow { pointer-events: none; position: fixed; width: 384px; height: 384px; border-radius: 9999px; filter: blur(64px); z-index: 0; }
    .glow-a { top: -160px; left: -160px; background: rgba(16,185,129,0.10); }
    .glow-b { bottom: -160px; right: -160px; background: rgba(20,184,166,0.10); }
    .wrap { width: 100%; max-width: 400px; position: relative; z-index: 1; }
    .brand { text-align: center; margin-bottom: 22px; }
    .logo { width: 56px; height: 56px; margin: 0 auto 8px auto; border-radius: 16px; background: linear-gradient(135deg, #10b981, #0f766e); display: flex; align-items: center; justify-content: center; box-shadow: 0 10px 15px -3px rgba(5,150,105,0.25), 0 4px 6px -4px rgba(5,150,105,0.25); }
    .logo svg { width: 28px; height: 28px; }
    .brand-name { font-size: 24px; font-weight: 800; letter-spacing: -0.025em; margin: 0; }
    .brand-sub { font-size: 14px; color: var(--text-muted); margin-top: 6px; }
    .card { background: var(--surface); border: 1px solid var(--border); padding: 24px; border-radius: 16px; box-shadow: 0 1px 2px rgba(15,23,42,0.04); width: 100%; }
    @media (prefers-color-scheme: dark) { .card { box-shadow: 0 1px 2px rgba(0,0,0,0.35); } }
    h2 { margin: 0 0 10px 0; text-align: center; font-size: 18px; font-weight: 800; letter-spacing: -0.015em; }
    .badge-box { text-align: center; margin-bottom: 18px; }
    .badge { display: inline-flex; align-items: center; background: var(--info-soft); color: var(--info-text); border: 1px solid var(--info-border); font-size: 12px; font-weight: 500; padding: 2px 10px; border-radius: 9999px; }
    .badge-success { background: var(--accent-soft); color: var(--accent-text); border-color: var(--accent-border); }
    .instructions { background: var(--surface-muted); border: 1px solid var(--border); border-radius: 12px; padding: 14px; margin-bottom: 16px; line-height: 1.6; font-size: 14px; }
    .instructions p { margin: 0 0 10px 0; }
    .instructions p:last-child { margin-bottom: 0; font-weight: 500; }
    .btn { display: flex; align-items: center; justify-content: center; width: 100%; height: 44px; padding: 0 20px; background: var(--accent); color: #ffffff; border: none; border-radius: 12px; font-family: inherit; font-size: 14px; font-weight: 600; cursor: pointer; text-align: center; box-shadow: 0 1px 2px rgba(0,0,0,0.05); transition: background-color 0.15s; }
    .btn:hover { background: var(--accent-hover); }
    .btn:active { background: #065f46; }
    .btn-retry { background: var(--danger); margin-top: 16px; }
    .btn-retry:hover { background: var(--danger-hover); }
    .link-muted { color: var(--text-muted); font-size: 13px; text-decoration: underline; text-underline-offset: 3px; }
    .link-muted:hover { color: var(--text); }

    .status-area { display: none; text-align: center; padding: 16px 4px 4px 4px; }
    .spinner { width: 44px; height: 44px; margin: 0 auto 12px auto; border: 4px solid var(--surface-muted); border-top: 4px solid var(--accent); border-radius: 50%; animation: spin 0.9s linear infinite; }
    @keyframes spin { 0% { transform: rotate(0deg); } 100% { transform: rotate(360deg); } }
    .timer-label { margin-top: 12px; font-size: 13px; color: var(--text-muted); }
    .timer-value { font-size: 24px; font-weight: 800; color: var(--accent); margin-top: 2px; font-variant-numeric: tabular-nums; letter-spacing: 0.02em; }

    .icon-svg { width: 52px; height: 52px; margin: 0 auto 10px auto; display: block; }
    .ic-ok-circle { fill: var(--accent-soft); stroke: var(--accent); }
    .ic-ok-mark { stroke: var(--accent); }
    .ic-err-circle { fill: var(--danger-soft); stroke: var(--danger); }
    .ic-err-mark { stroke: var(--danger); }
    .ic-err-dot { fill: var(--danger); }
    .status-title { font-weight: 700; font-size: 15px; margin-bottom: 4px; }
    .status-ok { color: var(--accent); }
    .status-sub { font-size: 13px; color: var(--text-muted); }
    .status-next { margin-top: 6px; color: var(--accent); font-weight: 500; }
    .error-msg { background: var(--danger-soft); border: 1px solid var(--danger-border); border-radius: 12px; padding: 12px; color: var(--danger-text); font-size: 13.5px; line-height: 1.5; text-align: right; }

    label { font-size: 12px; font-weight: 600; display: block; margin-top: 12px; color: var(--text); }
    input { font-family: inherit; }
    input:not([type="checkbox"]) { width: 100%; height: 44px; padding: 0 12px; margin-top: 6px; border: 1px solid var(--border); border-radius: 12px; background: var(--surface); color: var(--text); font-size: 14px; outline: none; transition: border-color 0.15s, box-shadow 0.15s; }
    input:not([type="checkbox"]):focus { border-color: #10b981; box-shadow: 0 0 0 3px var(--ring); }
    input::placeholder { color: var(--text-muted); opacity: 0.7; }
    input[readonly] { background-color: var(--surface-muted); color: var(--text-muted); cursor: not-allowed; }
    input[type="checkbox"] { accent-color: var(--accent); width: 16px; height: 16px; }
    .field-hint { font-size: 11px; color: var(--accent); font-weight: 600; margin-top: 4px; display: block; }
    .field-note { font-size: 11px; color: var(--text-muted); font-weight: 500; margin-top: 4px; display: block; }
    input[type="submit"] { background: var(--accent); color: #ffffff; border: none; margin-top: 20px; font-weight: 600; cursor: pointer; box-shadow: 0 1px 2px rgba(0,0,0,0.05); }
    input[type="submit"]:hover { background: var(--accent-hover); }
    input[type="submit"]:focus { box-shadow: 0 0 0 3px var(--ring); }
    .footer-note { display: flex; align-items: center; justify-content: center; gap: 6px; font-size: 11px; color: var(--text-muted); margin-top: 16px; }
    .footer-note svg { width: 14px; height: 14px; }
    .admin-divider { border-top: 1px dashed var(--border); margin-top: 16px; padding-top: 12px; text-align: center; }
    .admin-toggle { background: none; border: none; padding: 4px 8px; font-family: inherit; color: var(--text-muted); font-size: 11.5px; text-decoration: underline; text-underline-offset: 3px; opacity: 0.85; cursor: pointer; }
    .admin-toggle:hover { opacity: 1; color: var(--text); }
    .admin-box { display: none; margin-top: 12px; padding: 14px; border-radius: 12px; background: var(--surface-muted); border: 1px solid var(--border); text-align: right; }
    .admin-err { display: none; font-size: 12px; font-weight: 600; color: var(--danger-text); margin-top: 8px; }
  </style>
</head>
<body>
  <div class="glow glow-a"></div>
  <div class="glow glow-b"></div>
  <div class="wrap">
  <div class="brand">
    <div class="logo">
      <svg viewBox="0 0 24 24" fill="#ffffff" stroke="#ffffff" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M4 14a1 1 0 0 1-.78-1.63l9.9-10.2a.5.5 0 0 1 .86.46l-1.92 6.02A1 1 0 0 0 13 10h7a1 1 0 0 1 .78 1.63l-9.9 10.2a.5.5 0 0 1-.86-.46l1.92-6.02A1 1 0 0 0 11 14z"/></svg>
    </div>
    <div class="brand-name">SmartEC</div>
    <div class="brand-sub">ניהול וניטור מוני חשמל חכמים בזמן אמת</div>
  </div>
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
        <a href="javascript:void(0)" onclick="skipToManual()" class="link-muted">דילוג על בדיקת החיבור (לא מומלץ)</a>
      </div>

      <!-- מצב טעינה / בדיקה -->
      <div id="loadingArea" class="status-area">
        <div class="spinner"></div>
        <div class="status-title">בודק את החיבור למונה...</div>
        <div class="status-sub">מאמת את מדידת הצריכה...</div>
        <div class="timer-label">
          <div>זמן לסיום הבדיקה:</div>
          <div id="timerCountdown" class="timer-value">2:00</div>
        </div>
      </div>

      <!-- מצב הצלחה -->
      <div id="successArea" class="status-area">
        <svg class="icon-svg" viewBox="0 0 52 52">
          <circle class="ic-ok-circle" cx="26" cy="26" r="23" stroke-width="3"/>
          <path class="ic-ok-mark" d="M14 27 l8 8 l16 -16" stroke-width="3.5" fill="none" stroke-linecap="round" stroke-linejoin="round"/>
        </svg>
        <div class="status-title status-ok">חיבור תקין זוהה בהצלחה!</div>
        <div class="status-sub" id="pulseStats"></div>
        <div class="status-sub status-next">עובר לשלב הזנת הפרטים...</div>
      </div>

      <!-- מצב כשל / שגיאה -->
      <div id="errorArea" class="status-area">
        <svg class="icon-svg" viewBox="0 0 52 52">
          <circle class="ic-err-circle" cx="26" cy="26" r="23" stroke-width="3"/>
          <line class="ic-err-mark" x1="26" y1="15" x2="26" y2="30" stroke-width="3.5" stroke-linecap="round"/>
          <circle class="ic-err-dot" cx="26" cy="37" r="2"/>
        </svg>
        <div class="error-msg">
          המכשיר לא מחובר כראוי, יש לבדוק את החיבור, <strong>להפעיל מכשיר בעל צריכת חשמל גבוהה</strong> ולנסות שוב.
        </div>
        <button type="button" class="btn btn-retry" onclick="startCheck()">נסה שוב</button>
        <div style="text-align: center; margin-top: 12px;">
          <a href="javascript:void(0)" onclick="skipToManual()" class="link-muted">דילוג על בדיקת החיבור (לא מומלץ)</a>
        </div>
      </div>
    </div>

    <!-- שלב 2: הזנת פרטים -->
    <div id="step2" style="display:none;">
      <h2>הגדרת מונה חשמל</h2>
      <div class="badge-box"><span class="badge badge-success">שלב 2: הזנת פרטים</span></div>
      <form action="/save" method="POST">
        <label>שם רשת Wi-Fi:</label>
        <input type="text" name="ssid" required maxlength="32" placeholder="SSID" value="%SSID%" dir="ltr">

        <label>סיסמת Wi-Fi:</label>
        <input type="password" id="passField" name="pass" minlength="8" maxlength="63" placeholder="Password" value="%PASS%" dir="ltr">
        <div style="margin-top:8px; margin-bottom:4px; font-size:13px; text-align:right;">
          <label style="display:inline-flex; align-items:center; gap:6px; margin-top:0; font-weight:normal; color:var(--text-muted); cursor:pointer;">
            <input type="checkbox" onclick="var p=document.getElementById('passField'); p.type = (p.type==='password'?'text':'password');" style="width:auto; margin:0; vertical-align:middle;"> הצג סיסמה
          </label>
        </div>

        <label>קבוע פולסים (Imp/kWh):</label>
        <input type="number" name="imp" value="%IMP%" min="1" max="30000" required>

        <label>קריאת מונה נוכחית (kWh):</label>
        <input type="number" step="0.01" name="start_kwh" value="%START_KWH%" min="0" required>
        <span class="field-note">יש לוודא מול ערך המונה הנוכחי</span>

        <label>זמן סינון רעשים (ms):</label>
        <input type="number" id="debounceField" name="debounce" value="%DEBOUNCE%" min="10" max="2000" required readonly>
        <span class="field-hint" id="debounceHint">✓ נקבע אוטומטית לפי אורך הפולס שנמדד</span>

        <label>שם המונה (לדוגמה: דירה 1):</label>
        <input type="text" name="meter_name" required maxlength="50" placeholder="הזן את שם המונה" value="%METER_NAME%">

        <label>כתובת אימייל (לחיבור המערכת):</label>
        <input type="email" name="customer_email" required maxlength="100" placeholder="your@email.com" value="%EMAIL%" dir="ltr">

        <input type="submit" value="שמור והתחל">
      </form>
    </div>
    <div class="footer-note">
      <svg viewBox="0 0 24 24" fill="none" stroke="#059669" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M20 13c0 5-3.5 7.5-7.66 8.95a1 1 0 0 1-.67-.01C7.5 20.5 4 18 4 13V6a1 1 0 0 1 1-1c2 0 4.5-1.2 6.24-2.72a1.17 1.17 0 0 1 1.52 0C14.51 3.81 17 5 19 5a1 1 0 0 1 1 1z"/><path d="m9 12 2 2 4-4"/></svg>
      <span>אותה כתובת מייל תשמש לכניסה לאתר SmartEC</span>
    </div>

    <!-- איפוס הגדרות יצרן - בשלב זה מוצגת רק דרישת סיסמת מנהל; דף האזהרה והאיפוס הסופי מוצג רק לאחר אימות הסיסמה -->
    <div class="admin-divider">
      <button type="button" class="admin-toggle" onclick="toggleAdminBox()">איפוס הגדרות יצרן</button>
      <div id="adminResetBox" class="admin-box">
        <form id="adminAuthForm" action="/factory-reset-auth" method="POST" onsubmit="return verifyAdminBeforeNav(event)">
          <label style="margin-top:0;">סיסמת מנהל:</label>
          <input type="password" name="admin_pass" id="adminPassInput" placeholder="הזן סיסמת מנהל" dir="ltr" autocomplete="off" required>
          <div id="adminErrMsg" class="admin-err"></div>
          <button type="submit" class="btn btn-retry" id="adminResetBtn" style="margin-top:12px; height:40px; font-size:13px;">איפוס הגדרות יצרן</button>
        </form>
      </div>
    </div>
  </div>
  </div>

  <script>
    var pollTimer = null;
    var adminVerifiedPass = false;

    function toggleAdminBox() {
      var box = document.getElementById('adminResetBox');
      var err = document.getElementById('adminErrMsg');
      err.style.display = 'none';
      box.style.display = (box.style.display === 'block') ? 'none' : 'block';
    }

    function verifyAdminBeforeNav(ev) {
      if (adminVerifiedPass) return true;
      var passEl = document.getElementById('adminPassInput');
      var errEl = document.getElementById('adminErrMsg');
      var btnEl = document.getElementById('adminResetBtn');
      var formEl = document.getElementById('adminAuthForm');
      var pass = passEl.value;

      if (!pass) {
        if (ev && ev.preventDefault) ev.preventDefault();
        errEl.innerText = 'יש להזין סיסמת מנהל.';
        errEl.style.display = 'block';
        return false;
      }

      if (ev && ev.preventDefault) ev.preventDefault();
      errEl.style.display = 'none';
      btnEl.disabled = true;
      btnEl.innerText = 'מאמת סיסמה...';

      var xhr = new XMLHttpRequest();
      xhr.open('POST', '/factory-reset-verify', true);
      xhr.setRequestHeader('Content-Type', 'application/x-www-form-urlencoded');
      xhr.onreadystatechange = function() {
        if (xhr.readyState !== 4) return;
        if (xhr.status === 200) {
          adminVerifiedPass = true;
          formEl.submit();
        } else if (xhr.status === 403) {
          btnEl.disabled = false;
          btnEl.innerText = 'איפוס הגדרות יצרן';
          passEl.value = '';
          errEl.innerText = 'סיסמת מנהל שגויה.';
          errEl.style.display = 'block';
        } else {
          // גיבוי מלא למקרה ש-XHR נחסם ב-Captive Portal: שליחה ישירה של הטופס לשרת
          adminVerifiedPass = true;
          formEl.submit();
        }
      };
      xhr.send('admin_pass=' + encodeURIComponent(pass));
      return false;
    }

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
      fetch('/stop-test', { method: 'POST' })
        .then(function(r) { return r.json(); })
        .then(function(d) {
          if (d && d.current_kwh) {
            var kwhEl = document.querySelector('input[name="start_kwh"]');
            if (kwhEl) kwhEl.value = d.current_kwh;
          }
        })
        .catch(function(){});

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
            if (data.current_kwh) {
              var kwhEl = document.querySelector('input[name="start_kwh"]');
              if (kwhEl) kwhEl.value = data.current_kwh;
            }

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
    updateRtcBackup();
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
enum PulseTestState
{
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
volatile bool portal_counting_active = false; // האם להמשיך לספור פולסי צריכה בזמן שהפורטל פתוח (במכשיר שכבר הוגדר)

uint32_t test_start_millis = 0;
uint32_t pulse1_width_ms = 0;
uint32_t pulse2_width_ms = 0;
uint32_t measured_pulse_width = 0;
uint32_t calculated_debounce = 0;
uint32_t last_portal_activity_ms = 0;

double readStartKwhFromPrefs(Preferences &p)
{
  size_t len = p.getBytesLength("start_kwh");
  if (len == sizeof(double))
  {
    return p.getDouble("start_kwh", 0.0);
  }
  if (len == sizeof(float))
  {
    return (double)p.getFloat("start_kwh", 0.0f);
  }
  return 0.0;
}

String formatKwh2(double kwh)
{
  if (kwh < 0.0)
    kwh = 0.0;
  char buf[24];
  snprintf(buf, sizeof(buf), "%.2f", kwh);
  return String(buf);
}

String getFormattedCurrentMeterKwh()
{
  prefs.begin("power_meter", true);
  String cur_ssid = prefs.getString("ssid", "");
  uint16_t cur_imp = prefs.getUShort("imp_kwh", 100);
  double base_start_kwh = readStartKwhFromPrefs(prefs);
  uint32_t saved_pulses = prefs.getULong("pulses", 0);
  prefs.end();

  double cur_meter_kwh = base_start_kwh;
  if (cur_ssid.length() > 0 && cur_imp > 0)
  {
    uint32_t effective_pulses = (pulse_count > saved_pulses) ? pulse_count : saved_pulses;
    cur_meter_kwh = base_start_kwh + ((double)effective_pulses / (double)cur_imp);
  }

  return formatKwh2(cur_meter_kwh);
}

void executeFactoryReset()
{
  Serial.println("\n[SYSTEM] FULL FACTORY RESET TRIGGERED (Admin Web Portal)! Wiping ALL memory...");
  disablePulseInterrupt();
  prefs.begin("power_meter", false);
  prefs.clear(); // מחיקה מוחלטת כולל הטוקן
  prefs.end();

  hourly_save_count = 0;
  pulse_count = 0;
  pending_power_loss_alert = false;
  clearRtcBackup();

  // הבהוב מהיר בלד לאישור המחיקה המלאה (Active LOW: LOW=דולק, HIGH=כבוי)
  for (int i = 0; i < 8; i++)
  {
    digitalWrite(LED_PIN, LOW);
    delay(80);
    digitalWrite(LED_PIN, HIGH);
    delay(80);
  }

  Serial.println("[SYSTEM] All memory wiped. Restarting to provision as new...\n");
  delay(400);
  ESP.restart();
}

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
        if (portal_counting_active)
        {
          pulse_count++;
          updateRtcBackup();
        }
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
  last_portal_activity_ms = millis();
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

  disablePulseInterrupt();
  attachInterrupt(digitalPinToInterrupt(PULSE_PIN), onTestPulseChange, CHANGE);
  server.send(200, "application/json", "{\"status\":\"running\"}");
}

void handleTestStatus()
{
  last_portal_activity_ms = millis();
  // בדיקת פסק זמן של 120 שניות (2 דקות)
  if (test_is_running && (millis() - test_start_millis >= 120000))
  {
    test_state = PULSE_TEST_FAILED;
    test_is_running = false;
    detachInterrupt(digitalPinToInterrupt(PULSE_PIN));
    if (portal_counting_active)
    {
      enablePulseInterrupt();
    }
    Serial.println("[TEST] Status check: Test timed out after 2 minutes (120 seconds).");
  }

  if (test_state == PULSE_TEST_SUCCESS)
  {
    String json = "{\"status\":\"success\",\"pulse_width\":" + String(measured_pulse_width) +
                  ",\"debounce\":" + String(calculated_debounce) +
                  ",\"current_kwh\":\"" + getFormattedCurrentMeterKwh() + "\"}";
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
    if (remaining < 0)
      remaining = 0;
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
  last_portal_activity_ms = millis();
  test_is_running = false;
  test_state = PULSE_TEST_IDLE;
  detachInterrupt(digitalPinToInterrupt(PULSE_PIN));
  if (portal_counting_active)
  {
    enablePulseInterrupt();
  }
  Serial.println("[TEST] Pulse measurement skipped/stopped by user.");
  String json = "{\"status\":\"stopped\",\"current_kwh\":\"" + getFormattedCurrentMeterKwh() + "\"}";
  server.send(200, "application/json", json);
}

String urlDecodeValue(const String &src)
{
  String out;
  out.reserve(src.length());
  for (unsigned int i = 0; i < src.length(); i++)
  {
    char c = src[i];
    if (c == '+')
    {
      out += ' ';
    }
    else if (c == '%' && i + 2 < src.length())
    {
      auto hexVal = [](char h) -> int
      {
        if (h >= '0' && h <= '9')
          return h - '0';
        if (h >= 'a' && h <= 'f')
          return h - 'a' + 10;
        if (h >= 'A' && h <= 'F')
          return h - 'A' + 10;
        return -1;
      };
      int hi = hexVal(src[i + 1]);
      int lo = hexVal(src[i + 2]);
      if (hi >= 0 && lo >= 0)
      {
        out += (char)((hi << 4) | lo);
        i += 2;
      }
      else
      {
        out += c;
      }
    }
    else
    {
      out += c;
    }
  }
  return out;
}

String extractAdminPassFromRequest()
{
  String admin_pass = server.arg("admin_pass");
  if (admin_pass.length() == 0 && server.hasArg("plain"))
  {
    String raw = server.arg("plain");
    int idx = raw.indexOf("admin_pass=");
    if (idx >= 0)
    {
      int start = idx + 11;
      int amp = raw.indexOf('&', start);
      String encoded = (amp >= 0) ? raw.substring(start, amp) : raw.substring(start);
      admin_pass = urlDecodeValue(encoded);
    }
  }
  return admin_pass;
}

bool isValidAdminPassword(const String &admin_pass)
{
  return (admin_pass.length() > 0 && admin_pass == String(SECRET_ADMIN_RESET_PASS));
}

void handleFactoryResetVerify()
{
  last_portal_activity_ms = millis();
  String admin_pass = extractAdminPassFromRequest();
  if (!isValidAdminPassword(admin_pass))
  {
    Serial.println("[SETUP] Rejected admin password verification.");
    delay(500);
    server.send(403, "application/json; charset=utf-8", "{\"status\":\"forbidden\"}");
    return;
  }
  server.send(200, "application/json; charset=utf-8", "{\"status\":\"ok\"}");
}

void handleFactoryResetAuthPage()
{
  last_portal_activity_ms = millis();
  String admin_pass = extractAdminPassFromRequest();

  if (!isValidAdminPassword(admin_pass))
  {
    Serial.println("[SETUP] Unauthorized access attempt to factory reset warning page.");
    delay(500);
    String deniedHtml = R"rawliteral(
<!DOCTYPE html>
<html lang="he" dir="rtl">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>סיסמה שגויה — SmartEC</title>
  <style>
    :root { --bg:#f8fafc; --surface:#ffffff; --border:#e2e8f0; --text:#0f172a; --text-muted:#64748b; --danger:#e11d48; --accent:#059669; }
    @media (prefers-color-scheme: dark) { :root { --bg:#0b1120; --surface:#111827; --border:#1f2937; --text:#f8fafc; --text-muted:#94a3b8; } }
    * { box-sizing: border-box; }
    body { font-family: "Heebo", system-ui, -apple-system, sans-serif; background: var(--bg); color: var(--text); display: flex; justify-content: center; align-items: center; min-height: 100vh; margin: 0; padding: 16px; }
    .card { background: var(--surface); border: 1px solid var(--border); padding: 28px 22px; border-radius: 16px; width: 100%; max-width: 400px; text-align: center; }
    h2 { margin: 0 0 8px 0; color: var(--danger); font-size: 19px; font-weight: 800; }
    p { margin: 0 0 18px 0; color: var(--text-muted); font-size: 14px; }
    a.btn { display: flex; align-items: center; justify-content: center; height: 44px; background: var(--accent); color: #fff; text-decoration: none; border-radius: 12px; font-size: 14px; font-weight: 700; }
  </style>
</head>
<body>
  <div class="card">
    <h2>סיסמת מנהל שגויה</h2>
    <p>הגישה לאיפוס הגדרות יצרן מותרת למנהל מערכת בלבד.</p>
    <a class="btn" href="/">חזרה להגדרות המונה</a>
  </div>
</body>
</html>
)rawliteral";
    server.send(403, "text/html; charset=utf-8", deniedHtml);
    return;
  }

  String safe_pass = admin_pass;
  safe_pass.replace("&", "&amp;");
  safe_pass.replace("\"", "&quot;");
  safe_pass.replace("<", "&lt;");
  safe_pass.replace(">", "&gt;");

  String warnHtml = R"rawliteral(
<!DOCTYPE html>
<html lang="he" dir="rtl">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>אזהרה — איפוס הגדרות יצרן</title>
  <style>
    :root { --bg:#f8fafc; --surface:#ffffff; --surface-muted:#f1f5f9; --border:#e2e8f0; --text:#0f172a; --text-muted:#64748b; --danger:#e11d48; --danger-hover:#be123c; --danger-soft:#fff1f2; --danger-border:#fecdd3; --danger-text:#be123c; }
    @media (prefers-color-scheme: dark) {
      :root { --bg:#0b1120; --surface:#111827; --surface-muted:#1e293b; --border:#1f2937; --text:#f8fafc; --text-muted:#94a3b8; --danger-soft:rgba(244,63,94,0.13); --danger-border:rgba(244,63,94,0.35); --danger-text:#fda4af; }
    }
    * { box-sizing: border-box; }
    body { font-family: "Heebo", system-ui, -apple-system, "Segoe UI", Roboto, Arial, sans-serif; background: var(--bg); color: var(--text); display: flex; justify-content: center; align-items: center; min-height: 100vh; margin: 0; padding: 16px; -webkit-font-smoothing: antialiased; }
    .card { background: var(--surface); border: 1px solid var(--border); padding: 28px 22px; border-radius: 16px; box-shadow: 0 1px 2px rgba(15,23,42,0.05); width: 100%; max-width: 420px; text-align: center; }
    .icon-svg { width: 54px; height: 54px; margin: 0 auto 12px auto; display: block; }
    .ic-circle { fill: var(--danger-soft); stroke: var(--danger); }
    .ic-mark { stroke: var(--danger); }
    .ic-dot { fill: var(--danger); }
    h2 { margin: 0 0 12px 0; color: var(--danger); font-size: 20px; font-weight: 800; letter-spacing: -0.015em; }
    .warn-box { background: var(--danger-soft); border: 1px solid var(--danger-border); border-radius: 12px; padding: 14px; text-align: right; font-size: 13.5px; color: var(--danger-text); line-height: 1.6; margin-bottom: 18px; }
    .warn-box p { margin: 0 0 10px 0; }
    .warn-box p:last-child { margin-bottom: 0; }
    .btn-final { display: flex; align-items: center; justify-content: center; width: 100%; height: 46px; background: var(--danger); color: #ffffff; border: none; border-radius: 12px; font-family: inherit; font-size: 14.5px; font-weight: 700; cursor: pointer; transition: background-color 0.15s; }
    .btn-final:hover { background: var(--danger-hover); }
    .btn-back { display: flex; align-items: center; justify-content: center; width: 100%; height: 42px; margin-top: 10px; background: var(--surface-muted); color: var(--text); border: 1px solid var(--border); border-radius: 12px; text-decoration: none; font-size: 13.5px; font-weight: 600; }
    .brand { margin-top: 18px; font-size: 12px; font-weight: 800; color: var(--text-muted); }
  </style>
</head>
<body>
  <div class="card">
    <svg class="icon-svg" viewBox="0 0 52 52">
      <circle class="ic-circle" cx="26" cy="26" r="23" stroke-width="3"/>
      <line class="ic-mark" x1="26" y1="15" x2="26" y2="30" stroke-width="3.5" stroke-linecap="round"/>
      <circle class="ic-dot" cx="26" cy="37" r="2.2"/>
    </svg>
    <h2>אזהרה — איפוס הגדרות יצרן</h2>
    <div class="warn-box">
      <p><strong>שים לב:</strong> פעולה זו תמחק לצמיתות את כל נתוני המונה, קריאת הקוט"ש הנוכחית, הגדרות ה-Wi-Fi והטוקן השמור בבקר.</p>
      <p><strong>חשוב למנהל מערכת:</strong> במכשיר שכבר הוקצה בשרת <strong>ThingsBoard</strong>, חובה להסיר תחילה את ההתקן מהשרת לפני ביצוע הקצאה מחדש, כדי למנוע התנגשות כתובת MAC.</p>
    </div>
    <form action="/factory-reset" method="POST">
      <input type="hidden" name="admin_pass" value="%ADMIN_PASS%">
      <button type="submit" class="btn-final">ביצוע איפוס סופי</button>
    </form>
    <a class="btn-back" href="/">ביטול וחזרה להגדרות</a>
    <div class="brand">SmartEC</div>
  </div>
</body>
</html>
)rawliteral";
  warnHtml.replace("%ADMIN_PASS%", safe_pass);
  server.send(200, "text/html; charset=utf-8", warnHtml);
}

void handleFactoryReset()
{
  last_portal_activity_ms = millis();
  String admin_pass = extractAdminPassFromRequest();

  if (!isValidAdminPassword(admin_pass))
  {
    Serial.println("[SETUP] Rejected web factory reset attempt (invalid admin password).");
    delay(600);
    server.sendHeader("Location", "/", true);
    server.send(302, "text/plain", "");
    return;
  }

  Serial.println("[SETUP] Admin password verified! Executing final factory reset...");
  String doneHtml = R"rawliteral(
<!DOCTYPE html>
<html lang="he" dir="rtl">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>איפוס יצרן מתבצע — SmartEC</title>
  <style>
    :root { --bg:#f8fafc; --surface:#ffffff; --border:#e2e8f0; --text:#0f172a; --text-muted:#64748b; --danger:#e11d48; }
    @media (prefers-color-scheme: dark) { :root { --bg:#0b1120; --surface:#111827; --border:#1f2937; --text:#f8fafc; --text-muted:#94a3b8; } }
    * { box-sizing: border-box; }
    body { font-family: "Heebo", system-ui, -apple-system, sans-serif; background: var(--bg); color: var(--text); display: flex; justify-content: center; align-items: center; min-height: 100vh; margin: 0; padding: 16px; }
    .card { background: var(--surface); border: 1px solid var(--border); padding: 28px 22px; border-radius: 16px; width: 100%; max-width: 400px; text-align: center; }
    h2 { margin: 0 0 8px 0; color: var(--danger); font-size: 20px; font-weight: 800; }
    p { margin: 0; color: var(--text-muted); font-size: 14px; line-height: 1.6; }
  </style>
</head>
<body>
  <div class="card">
    <h2>איפוס הגדרות יצרן מתבצע...</h2>
    <p>כל הזיכרון נמחק כעת והבקר מאתחל את עצמו מחדש.</p>
  </div>
</body>
</html>
)rawliteral";
  server.send(200, "text/html; charset=utf-8", doneHtml);
  delay(800); // מתן זמן לדפדפן להציג את דף הסיום לפני ניתוק ה-AP
  executeFactoryReset();
}

void handleSave()
{
  last_portal_activity_ms = millis();
  String ssid = server.arg("ssid");
  ssid.trim();
  if (ssid.length() > 32)
    ssid = ssid.substring(0, 32);
  String pass = server.arg("pass").substring(0, 63);

  int imp = server.arg("imp").toInt();
  if (imp <= 0 || imp > 30000)
    imp = 100;

  double start_kwh = strtod(server.arg("start_kwh").c_str(), nullptr);
  if (start_kwh < 0.0)
    start_kwh = 0.0;
  // עיגול ל-2 ספרות אחרי הנקודה בהתאם לתצוגת מוני החשמל
  start_kwh = floor((start_kwh * 100.0) + 0.5) / 100.0;

  int debounce = server.arg("debounce").toInt();
  if (debounce <= 0 && calculated_debounce > 0)
    debounce = calculated_debounce;
  if (debounce < 10 || debounce > 2000)
    debounce = 80;

  // דריכת פסיקת החומרה מיד ברגע הלחיצה - ספירת פולסים מיידית ברקע!
  detachInterrupt(digitalPinToInterrupt(PULSE_PIN));
  debounce_time_ms = (uint32_t)debounce;
  pulse_count = 0;
  pending_power_loss_alert = false;
  updateRtcBackup();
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
  Serial.printf("[SETUP] Received SSID: '%s' (Length: %d)\n", ssid.c_str(), ssid.length());
  Serial.printf("[SETUP] Received Password Length: %d chars\n", pass.length());
  Serial.printf("[SETUP] Received Meter Name: %s\n", meter_name.c_str());
  Serial.printf("[SETUP] Received Email: %s\n", customer_email.c_str());
  Serial.printf("[SETUP] Saved Debounce: %d ms\n", debounce);

  prefs.begin("power_meter", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.putUShort("imp_kwh", (uint16_t)imp);
  prefs.putDouble("start_kwh", start_kwh);
  prefs.putUShort("debounce", (uint16_t)debounce);

  // שמירת שם המונה והמייל
  prefs.putString("meter_name", meter_name);
  prefs.putString("email", customer_email);

  prefs.putULong("pulses", 0);
  prefs.putBool("need_attr_sync", true);
  prefs.putBool("drd_armed", false);
  prefs.end();

  String safe_email = customer_email;
  safe_email.replace("&", "&amp;");
  safe_email.replace("<", "&lt;");
  safe_email.replace(">", "&gt;");

  String html = R"rawliteral(
<!DOCTYPE html>
<html lang="he" dir="rtl">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>ההגדרות נשמרו — SmartEC</title>
  <style>
    :root { --bg:#f8fafc; --surface:#ffffff; --surface-muted:#f1f5f9; --border:#e2e8f0; --text:#0f172a; --text-muted:#64748b; --accent:#059669; --accent-hover:#047857; --accent-soft:#ecfdf5; --accent-border:#a7f3d0; --accent-text:#047857; --warn-soft:#fffbeb; --warn-border:#fde68a; --warn-title:#b45309; --warn-text:#92400e; }
    @media (prefers-color-scheme: dark) {
      :root { --bg:#0b1120; --surface:#111827; --surface-muted:#1e293b; --border:#1f2937; --text:#f8fafc; --text-muted:#94a3b8; --accent-soft:rgba(16,185,129,0.14); --accent-border:rgba(16,185,129,0.3); --accent-text:#6ee7b7; --warn-soft:rgba(245,158,11,0.12); --warn-border:rgba(245,158,11,0.32); --warn-title:#fbbf24; --warn-text:#fde68a; }
    }
    * { box-sizing: border-box; }
    html, body { background: var(--bg); }
    body { font-family: "Heebo", system-ui, -apple-system, "Segoe UI", Roboto, Arial, sans-serif; display: flex; justify-content: center; align-items: center; min-height: 100vh; margin: 0; padding: 16px; color: var(--text); -webkit-font-smoothing: antialiased; }
    .card { background: var(--surface); border: 1px solid var(--border); padding: 28px 22px; border-radius: 16px; box-shadow: 0 1px 2px rgba(15,23,42,0.04); width: 100%; max-width: 420px; text-align: center; }
    .icon-svg { width: 54px; height: 54px; margin: 0 auto 12px auto; display: block; }
    .ic-ok-circle { fill: var(--accent-soft); stroke: var(--accent); }
    .ic-ok-mark { stroke: var(--accent); }
    h2 { margin: 0 0 6px 0; color: var(--accent); font-size: 20px; font-weight: 800; letter-spacing: -0.015em; }
    .lead { margin: 0; color: var(--text-muted); font-size: 13.5px; line-height: 1.55; }
    .dash-box { margin-top: 18px; padding: 16px; border-radius: 14px; background: var(--accent-soft); border: 1px solid var(--accent-border); text-align: right; }
    .dash-title { font-size: 14px; font-weight: 800; color: var(--accent-text); margin: 0 0 6px 0; }
    .dash-text { font-size: 13px; color: var(--text); line-height: 1.55; margin: 0; }
    .email-pill { display: inline-block; margin-top: 8px; padding: 4px 10px; border-radius: 8px; background: var(--surface); border: 1px solid var(--border); font-size: 13px; font-weight: 700; color: var(--text); word-break: break-all; }
    .btn-dash { display: flex; align-items: center; justify-content: center; gap: 6px; width: 100%; height: 44px; margin-top: 14px; background: var(--accent); color: #ffffff; text-decoration: none; border-radius: 11px; font-size: 14px; font-weight: 700; transition: background-color 0.15s; }
    .btn-dash:hover { background: var(--accent-hover); }
    .url-row { display: flex; align-items: center; justify-content: space-between; gap: 8px; margin-top: 10px; padding-top: 8px; border-top: 1px solid var(--accent-border); font-size: 12px; color: var(--text-muted); }
    .copy-btn { background: var(--surface); color: var(--text); border: 1px solid var(--border); border-radius: 7px; padding: 3px 9px; font-family: inherit; font-size: 11.5px; font-weight: 600; cursor: pointer; white-space: nowrap; }
    .warn-box { margin-top: 16px; padding: 14px; border-radius: 14px; background: var(--warn-soft); border: 1px solid var(--warn-border); text-align: right; }
    .warn-title { font-size: 13.5px; font-weight: 800; color: var(--warn-title); margin: 0 0 6px 0; }
    .warn-desc { font-size: 12.5px; color: var(--warn-text); line-height: 1.55; margin: 0 0 8px 0; }
    .warn-steps { margin: 0; padding-right: 18px; font-size: 12.5px; color: var(--text); line-height: 1.6; }
    .warn-steps li { margin-bottom: 4px; }
    .warn-steps li:last-child { margin-bottom: 0; }
    .brand { margin-top: 18px; font-size: 12px; font-weight: 800; color: var(--text-muted); letter-spacing: -0.01em; }
  </style>
</head>
<body>
  <div class="card">
    <svg class="icon-svg" viewBox="0 0 52 52">
      <circle class="ic-ok-circle" cx="26" cy="26" r="23" stroke-width="3"/>
      <path class="ic-ok-mark" d="M14 27 l8 8 l16 -16" stroke-width="3.5" fill="none" stroke-linecap="round" stroke-linejoin="round"/>
    </svg>
    <h2>ההגדרות נשמרו בהצלחה!</h2>
    <p class="lead">המונה מתנתק כעת מרשת ההגדרות ומתחבר לרשת ה-Wi-Fi הביתית שלך.</p>

    <div class="dash-box">
      <div class="dash-title">צפייה בנתוני הצריכה — SmartEC Dashboard</div>
      <p class="dash-text">לאחר שהטלפון יתחבר מחדש לאינטרנט, היכנסו ללוח הבקרה של SmartEC והזינו בכניסה את כתובת האימייל שאיתה התחברתם למונה:</p>
      <div class="email-pill" dir="ltr">%SAVED_EMAIL%</div>
      <a class="btn-dash" href="https://smartecdashboard.vercel.app/" target="_blank" rel="noopener noreferrer">כניסה ל-SmartEC Dashboard ↗</a>
      <div class="url-row">
        <span dir="ltr" style="overflow:hidden; text-overflow:ellipsis;">smartecdashboard.vercel.app</span>
        <button type="button" class="copy-btn" id="copyBtn" onclick="copyDashUrl()">העתק קישור</button>
      </div>
    </div>

    <div class="warn-box">
      <div class="warn-title">⚠️ הנורה על הבקר מהבהבת במהירות ברציפות?</div>
      <p class="warn-desc">הבהוב מהיר ורציף מעיד שהבקר לא הצליח להתחבר לרשת ה-Wi-Fi שהוזנה (למשל עקב טעות בסיסמה, בחירת רשת בתדר 5GHz במקום 2.4GHz, או קליטה חלשה). במקרה כזה יש לאפס לפורטל ההגדרות ולבדוק את פרטי הרשת:</p>
      <ol class="warn-steps">
        <li>לחצו לחיצה קצרה על כפתור <strong>RST</strong> שעל הבקר — הנורה תידלק באור קבוע למשך 3 שניות.</li>
        <li>בזמן שהנורה דולקת קבוע, לחצו <strong>פעם נוספת</strong> על כפתור <strong>RST</strong> (לחיצה כפולה).</li>
        <li>רשת ההגדרות <strong>SmartMeter-Setup</strong> תיפתח מחדש — התחברו אליה, בדקו ותקנו את שם הרשת (2.4GHz) והסיסמה, ושמרו שנית.</li>
      </ol>
    </div>

    <div class="brand">SmartEC</div>
  </div>
  <script>
    function copyDashUrl() {
      var u = 'https://smartecdashboard.vercel.app/';
      var b = document.getElementById('copyBtn');
      if (navigator.clipboard && navigator.clipboard.writeText) {
        navigator.clipboard.writeText(u).then(function() { b.innerText = '✓ הועתק'; });
      } else {
        var t = document.createElement('textarea');
        t.value = u;
        document.body.appendChild(t);
        t.select();
        try { document.execCommand('copy'); b.innerText = '✓ הועתק'; } catch (e) {}
        document.body.removeChild(t);
      }
    }
  </script>
</body>
</html>
)rawliteral";
  html.replace("%SAVED_EMAIL%", safe_email);
  server.send(200, "text/html; charset=utf-8", html);

  // השהיה של 2.5 שניות להשלמת שליחת דף הסיום - פסיקת הפולסים פועלת וסופרת ברקע
  delay(2500);

  // גיבוי כל פולס שנקלט בזמן ההשהיה אל זיכרון ה-Flash וה-RTC לפני האתחול
  if (pulse_count > 0)
  {
    prefs.begin("power_meter", false);
    prefs.putULong("pulses", pulse_count);
    prefs.end();
    updateRtcBackup();
    Serial.printf("[SETUP] Preserved %lu pulse(s) captured during confirmation delay!\n", (unsigned long)pulse_count);
  }

  ESP.restart();
}

void handleRoot()
{
  last_portal_activity_ms = millis();
  prefs.begin("power_meter", true);
  String cur_ssid = prefs.getString("ssid", "");
  String cur_pass = prefs.getString("pass", "");
  uint16_t cur_imp = prefs.getUShort("imp_kwh", 100);
  uint16_t cur_debounce = (calculated_debounce > 0) ? (uint16_t)calculated_debounce : prefs.getUShort("debounce", 80);
  String cur_meter_name = prefs.getString("meter_name", "");
  String cur_email = prefs.getString("email", "");
  prefs.end();

  String start_kwh_str = getFormattedCurrentMeterKwh();

  String page = FPSTR(config_html);
  page.replace("%SSID%", cur_ssid);
  page.replace("%PASS%", cur_pass);
  page.replace("%IMP%", String(cur_imp));
  page.replace("%START_KWH%", start_kwh_str);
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

  // גיבוי פולסים אחרונים מ-RTC ל-Flash לפני הכניסה לפורטל כדי שיוצגו במדויק ולא יאבדו
  prefs.begin("power_meter", false);
  String existing_ssid = prefs.getString("ssid", "");
  bool has_existing_config = (existing_ssid.length() > 0);
  if (has_existing_config)
  {
    uint32_t saved_pulses = prefs.getULong("pulses", 0);
    if (pulse_count > saved_pulses)
    {
      prefs.putULong("pulses", pulse_count);
    }
  }
  prefs.end();
  test_is_running = false;
  test_state = PULSE_TEST_IDLE;
  portal_counting_active = has_existing_config;
  pinMode(PULSE_PIN, INPUT_PULLUP);
  if (portal_counting_active)
  {
    enablePulseInterrupt(); // המשך ספירת פולסים רציפה גם בזמן שהפורטל פתוח!
  }

  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_AP_STA); // מצב משולב יציב יותר בדרייבר של ESP32-C3
  delay(100);
  WiFi.setSleep(false);
  WiFi.setTxPower(C3_WIFI_TX_POWER); // הגבלת עוצמת השידור ל-8.5dBm מייצבת את מתח הרגולטור המובנה ומונעת נפילות מתח

  IPAddress apIP(192, 168, 4, 1);
  WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
  bool ap_ok = WiFi.softAP("SmartMeter-Setup", SECRET_METER_AP_PASS);
  if (!ap_ok)
  {
    Serial.println("[SETUP] WARNING: softAP start reported false, retrying on channel 6...");
    WiFi.softAP("SmartMeter-Setup", SECRET_METER_AP_PASS, 6);
  }

  // הפעלת שרת DNS עבור Captive Portal (מנתב את כל בקשות הדומיינים ל-IP של הבקר)
  dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());

  server.on("/", HTTP_GET, handleRoot);
  server.on("/hotspot-detect.html", HTTP_GET, handleRoot); // תמיכה ישירה במכשירי Apple
  server.on("/generate_204", HTTP_GET, handleRoot);        // תמיכה ישירה במכשירי Android
  server.on("/start-test", handleStartTest);
  server.on("/stop-test", handleStopTest);
  server.on("/test-status", HTTP_GET, handleTestStatus);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/factory-reset-verify", HTTP_POST, handleFactoryResetVerify);
  server.on("/factory-reset-auth", HTTP_POST, handleFactoryResetAuthPage);
  server.on("/factory-reset", HTTP_POST, handleFactoryReset);

  // הפניה אוטומטית של כל שאר הבקשות ל-Captive Portal (302 Redirect)
  server.onNotFound([]()
                    {
    server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
    server.send(302, "text/plain", ""); });

  server.begin();

  Serial.println("[SETUP] Portal started successfully with Captive Portal enabled.");
  Serial.print("[SETUP] Connect to AP 'SmartMeter-Setup' and browse to: http://");
  Serial.println(WiFi.softAPIP());

  unsigned long previousMillis = 0;
  bool ledState = LOW;
  last_portal_activity_ms = millis();

  while (true)
  {
    dnsServer.processNextRequest(); // עיבוד בקשות DNS
    server.handleClient();          // טיפול בבקשות HTTP לדף ההגדרות

    // הגנה על הסוללה: סגירה אוטומטית של הפורטל אחרי 5 דקות ללא פעילות (רק אם המכשיר כבר מוגדר)
    if (has_existing_config && !test_is_running && (millis() - last_portal_activity_ms >= PORTAL_TIMEOUT_MS))
    {
      Serial.println("\n[SETUP] Portal inactivity timeout (5 min) reached. Saving pulses, closing AP and resuming normal operation...");
      prefs.begin("power_meter", false);
      prefs.putULong("pulses", pulse_count);
      prefs.end();
      updateRtcBackup();
      digitalWrite(LED_PIN, HIGH);
      dnsServer.stop();
      server.stop();
      WiFi.softAPdisconnect(true);
      delay(100);
      WiFi.mode(WIFI_OFF);
      delay(100);
      ESP.restart();
    }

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
          uint32_t diff = (pulse1_width_ms > pulse2_width_ms) ? (pulse1_width_ms - pulse2_width_ms) : (pulse2_width_ms - pulse1_width_ms);

          uint32_t max_allowed_diff = (pulse1_width_ms * 20) / 100;
          if (max_allowed_diff < 15)
            max_allowed_diff = 15;

          Serial.printf("[TEST] Pulse 2: %lu ms (diff: %lu ms, allowed: %lu ms)\n",
                        pulse2_width_ms, diff, max_allowed_diff);

          if (diff <= max_allowed_diff)
          {
            measured_pulse_width = (pulse1_width_ms + pulse2_width_ms) / 2;
            calculated_debounce = measured_pulse_width + 30; // 30ms מעל אורך הפולס שנמדד
            test_state = PULSE_TEST_SUCCESS;
            test_is_running = false;
            detachInterrupt(digitalPinToInterrupt(PULSE_PIN));
            if (portal_counting_active)
            {
              enablePulseInterrupt();
            }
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
        if (portal_counting_active)
        {
          enablePulseInterrupt();
        }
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

bool loadConfiguration(String &ssid, String &pass, bool *out_rtc_survived = nullptr)
{
  prefs.begin("power_meter", true);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");

  if (ssid.length() == 0)
  {
    prefs.end();
    if (out_rtc_survived)
      *out_rtc_survived = false;
    return false;
  }

  pulses_per_kwh_rtc = prefs.getUShort("imp_kwh", 100);
  initial_kwh_rtc = readStartKwhFromPrefs(prefs);
  debounce_time_ms = prefs.getUShort("debounce", 80); // טעינת זמן הסינון
  uint32_t flash_pulses = prefs.getULong("pulses", 0);
  prefs.end();

  // בדיקה האם גיבוי ה-RTC_NOINIT שרד (מגן על הפולסים של השעה האחרונה בלחיצה שגויה על RST!)
  bool rtc_ok = isRtcBackupValid() && (rtc_backup.pulses >= flash_pulses);
  if (rtc_ok)
  {
    pulse_count = rtc_backup.pulses;
    hourly_save_count = rtc_backup.hourly_count;
    if (rtc_backup.power_loss_pending)
    {
      pending_power_loss_alert = true;
    }
    // אם היו פולסים ב-RTC שטרם נשמרו ל-Flash, מגבים אותם מיד ל-Flash לביטחון מלא
    if (pulse_count > flash_pulses)
    {
      prefs.begin("power_meter", false);
      prefs.putULong("pulses", pulse_count);
      prefs.end();
    }
    Serial.printf("[RTC-BACKUP] Restored %lu pulses & cycle %u/%u after reset!\n",
                  (unsigned long)pulse_count, hourly_save_count, (unsigned int)DAILY_TX_HOURS_TARGET);
  }
  else
  {
    pulse_count = flash_pulses;
    hourly_save_count = 0;
    updateRtcBackup();
  }

  if (out_rtc_survived)
    *out_rtc_survived = rtc_ok;

  /* [LEGACY_BATCH_MODE] last_hourly_pulse_count = pulse_count; */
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

// ============================================================
// דגימת מתח סוללה מפין GPIO 0 (ADC1_CH0) דרך מחלק מתח שני נגדי 1M
// ============================================================
float readBatteryVoltage()
{
  pinMode(BATTERY_ADC_PIN, INPUT);
  // הגדרת ניחות מקסימלי (11dB) המאפשר מדידה עד כ-2.5V בפין (שווה ערך לעד 5.0V בסוללה עם יחס 1:2)
  analogSetPinAttenuation(BATTERY_ADC_PIN, ADC_11db);

  // קריאת דמה ראשונית לטעינת קבל הדגימה הפנימי של ה-ADC דרך נגדי ה-1M (העכבה גבוהה)
  analogReadMilliVolts(BATTERY_ADC_PIN);
  delay(2);

  // ביצוע ממוצע של 16 דגימות לסינון רעשים ודיוק מקסימלי
  uint32_t sum_mv = 0;
  const int SAMPLES = 16;
  for (int i = 0; i < SAMPLES; i++)
  {
    sum_mv += analogReadMilliVolts(BATTERY_ADC_PIN);
    delayMicroseconds(250);
  }

  float pin_mv = (float)sum_mv / (float)SAMPLES;
  float bat_voltage = ((pin_mv * VOLTAGE_DIVIDER_RATIO) / 1000.0f) * BATTERY_CALIBRATION_FACTOR;

  Serial.printf("[BATTERY] ADC Pin: %.1f mV | Battery Voltage: %.2f V\n", pin_mv, bat_voltage);

  return bat_voltage;
}

/* [LEGACY_BATCH_MODE] - סנכרון NTP (לא נדרש כעת; שרת ThingsBoard מבצע החתמת זמן אוטומטית)
// ============================================================
// סנכרון שעון רשת (NTP) לצורך חותמות זמן מדויקות ב-ThingsBoard
// ============================================================
void syncNtpTime()
{
  Serial.print("[NTP] Checking / syncing network time via NTP...");
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  time_t now = time(nullptr);
  uint32_t start_ms = millis();
  while (now < 1700000000 && millis() - start_ms < 2500)
  {
    delay(100);
    now = time(nullptr);
  }
  if (now >= 1700000000)
  {
    Serial.printf(" OK (Epoch: %lu)\n", (unsigned long)now);
  }
  else
  {
    Serial.println(" NTP timeout, continuing with current RTC time.");
  }
}
*/

// ============================================================
// פונקציות עזר לפענוח שמות שגיאות ומצבי מערכת ללוג
// ============================================================
const char *getResetReasonName(esp_reset_reason_t reason)
{
  switch (reason)
  {
  case ESP_RST_POWERON:
    return "POWERON (Cold power-on / Battery connect)";
  case ESP_RST_EXT:
    return "EXT (External pin reset)";
  case ESP_RST_SW:
    return "SW (Software reset / restart)";
  case ESP_RST_PANIC:
    return "PANIC (Software crash / exception)";
  case ESP_RST_INT_WDT:
    return "INT_WDT (Interrupt watchdog)";
  case ESP_RST_TASK_WDT:
    return "TASK_WDT (Task watchdog)";
  case ESP_RST_WDT:
    return "WDT (Other watchdog)";
  case ESP_RST_DEEPSLEEP:
    return "DEEPSLEEP (Normal deep sleep wakeup)";
  case ESP_RST_BROWNOUT:
    return "BROWNOUT (Voltage dip / brownout)";
  case ESP_RST_SDIO:
    return "SDIO";
  default:
    return "UNKNOWN";
  }
}

const char *getWiFiStatusName(wl_status_t status)
{
  switch (status)
  {
  case WL_NO_SHIELD:
    return "NO_SHIELD (255)";
  case WL_IDLE_STATUS:
    return "IDLE_STATUS (0)";
  case WL_NO_SSID_AVAIL:
    return "NO_SSID_AVAIL (1 - Cannot find network/SSID)";
  case WL_SCAN_COMPLETED:
    return "SCAN_COMPLETED (2)";
  case WL_CONNECTED:
    return "CONNECTED (3)";
  case WL_CONNECT_FAILED:
    return "CONNECT_FAILED (4 - Wrong password / Auth error)";
  case WL_CONNECTION_LOST:
    return "CONNECTION_LOST (5)";
  case WL_DISCONNECTED:
    return "DISCONNECTED (6 - Still disconnected / Out of range)";
  default:
    return "UNKNOWN";
  }
}

const char *getWifiDisconnectReasonName(uint8_t r)
{
  switch (r)
  {
  case 1:
    return "UNSPECIFIED";
  case 2:
    return "AUTH_EXPIRE (Authentication expired / RF power dip)";
  case 3:
    return "AUTH_LEAVE";
  case 4:
    return "ASSOC_EXPIRE";
  case 5:
    return "ASSOC_TOOMANY";
  case 6:
    return "NOT_AUTHED";
  case 7:
    return "NOT_ASSOCED";
  case 8:
    return "ASSOC_LEAVE";
  case 9:
    return "ASSOC_NOT_AUTHED";
  case 10:
    return "DISASSOC_PWRCAP_BAD";
  case 11:
    return "DISASSOC_SUPCHAN_BAD";
  case 12:
    return "BSS_TRANSITION_DISASSOC";
  case 13:
    return "IE_INVALID";
  case 14:
    return "MIC_FAILURE";
  case 15:
    return "4WAY_HANDSHAKE_TIMEOUT (Wrong WiFi password!)";
  case 16:
    return "GROUP_KEY_UPDATE_TIMEOUT";
  case 17:
    return "IE_IN_4WAY_DIFFERS";
  case 18:
    return "GROUP_CIPHER_INVALID";
  case 19:
    return "PAIRWISE_CIPHER_INVALID";
  case 20:
    return "AKMP_INVALID";
  case 21:
    return "UNSUPP_RSN_IE_VERSION";
  case 22:
    return "INVALID_RSN_IE_CAP";
  case 23:
    return "802_1X_AUTH_FAILED";
  case 24:
    return "CIPHER_SUITE_REJECTED";
  case 39:
    return "PEER_TIMEOUT (AP timed out waiting for handshake response)";
  case 200:
    return "BEACON_TIMEOUT (Lost AP beacon / Signal dropped)";
  case 201:
    return "NO_AP_FOUND (SSID not found on 2.4GHz! Out of range or 5GHz-only)";
  case 202:
    return "AUTH_FAIL (Wrong WiFi password!)";
  case 203:
    return "ASSOC_FAIL (Association failed / AP rejected connection)";
  case 204:
    return "HANDSHAKE_TIMEOUT (Handshake failed)";
  case 205:
    return "CONNECTION_FAIL";
  case 206:
    return "AP_TSF_RESET";
  case 207:
    return "ROAMING";
  default:
    return "UNKNOWN_CODE";
  }
}

const char *getMqttStateName(int state)
{
  switch (state)
  {
  case -4:
    return "CONNECTION_TIMEOUT (Server took too long to answer)";
  case -3:
    return "CONNECTION_LOST";
  case -2:
    return "CONNECT_FAILED (SSL handshake failed / TCP refused / DNS failed)";
  case -1:
    return "DISCONNECTED";
  case 0:
    return "CONNECTED";
  case 1:
    return "BAD_PROTOCOL";
  case 2:
    return "BAD_CLIENT_ID";
  case 3:
    return "UNAVAILABLE";
  case 4:
    return "BAD_CREDENTIALS (Token rejected by ThingsBoard!)";
  case 5:
    return "UNAUTHORIZED (Device unauthorized)";
  default:
    return "UNKNOWN";
  }
}

/* [LEGACY_BATCH_MODE] - הלוגיקה הקודמת (אגירת רשומות שעתיות ב-RTC ושידור מרוכז כל 12 שעות עם NTP):
// ============================================================
// דגימה שעתית, אגירת נתונים ב-RTC ושידור מרוכז ל-ThingsBoard (פעם ב-12 שעות או שידור ידני)
// ============================================================
void sendHourlyData(bool is_manual = false)
{
  // 1. דגימת מתח סוללה עבור השעה הנוכחית במצב מנוחה (לפני כל הפעלת WiFi או עומס תקשורת)
  current_battery_voltage = readBatteryVoltage();
  last_battery_voltage = current_battery_voltage;
  Serial.printf("[BATT-IDLE] Battery voltage (idle, WiFi OFF): %.2f V\n", current_battery_voltage);

  uint32_t current_pulses = pulse_count;
  uint32_t hourly_pulses = (current_pulses >= last_hourly_pulse_count) ? (current_pulses - last_hourly_pulse_count) : 0;
  float total_kwh = initial_kwh_rtc + ((float)current_pulses / (float)pulses_per_kwh_rtc);

  uint32_t now_sec = getRtcSeconds();
  float elapsed_hours = 1.0f;
  if (last_sync_epoch_sec > 0 && now_sec > last_sync_epoch_sec)
  {
    elapsed_hours = (float)(now_sec - last_sync_epoch_sec) / 3600.0f;
    if (elapsed_hours < 0.001f)
      elapsed_hours = 0.001f; // הגנה מפני חלוקה באפס (מותאם גם לדגימות קצרות של 30 שניות)
  }
  float avg_power_watts = (((float)hourly_pulses * 1000.0f) / (float)pulses_per_kwh_rtc) / elapsed_hours;

  // 2. שמירת הרשומה השעתית בבאפר RTC (המכיל עד 48 שעות)
  if (rtc_records_count >= MAX_HOURLY_RECORDS)
  {
    // הזזת מערך שמאלה במקרה של חריגה כדי לשמור את הרשומות העדכניות ביותר
    for (int i = 0; i < MAX_HOURLY_RECORDS - 1; i++)
    {
      rtc_records[i] = rtc_records[i + 1];
    }
    rtc_records_count = MAX_HOURLY_RECORDS - 1;
  }

  rtc_records[rtc_records_count].ts_epoch_sec = now_sec;
  rtc_records[rtc_records_count].total_kwh = total_kwh;
  rtc_records[rtc_records_count].avg_power_watts = avg_power_watts;
  rtc_records[rtc_records_count].battery_voltage = current_battery_voltage;
  rtc_records_count++;

  if (!is_manual)
  {
    // שמירת גיבוי פולסים לפלאש בכל מחזור דגימה
    prefs.begin("power_meter", false);
    prefs.putULong("pulses", pulse_count);
    prefs.end();
    Serial.printf("[FLASH] Saved pulse count: %lu | Stored record %d/%d\n",
                  (unsigned long)pulse_count, rtc_records_count, (int)BATCH_TX_RECORDS_TARGET);

    last_hourly_pulse_count = current_pulses;
    last_sync_epoch_sec = now_sec;
  }
  else
  {
    Serial.println("\n[MANUAL] Manual transmission triggered - transmitting immediately!");
  }

  // 3. בדיקה האם הגיע הזמן לשדר ל-ThingsBoard (בשידור ידני, כשהיעד הושג, או כשהבאפר מלא)
  bool should_transmit = is_manual || (rtc_records_count >= BATCH_TX_RECORDS_TARGET) || (rtc_records_count >= MAX_HOURLY_RECORDS);

  if (!should_transmit)
  {
    Serial.printf("[SAMPLE] Record %d/%d stored in RTC (Batt: %.2fV, kWh: %.3f, Power: %.0fW). Sleeping without WiFi!\n",
                  rtc_records_count, (int)BATCH_TX_RECORDS_TARGET, current_battery_voltage, total_kwh, avg_power_watts);
    return; // יציאה מידית חזרה לשינה עמוקה מבלי להפעיל WiFi כלל!
  }

  // 4. שידור מרוכז (Batch Transmission) ל-ThingsBoard
  Serial.printf("\n[BATCH TX] Initiating WiFi transmission for %d accumulated records...\n", rtc_records_count);

  String ssid, pass, tb_token;
  prefs.begin("power_meter", true);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  tb_token = prefs.getString("tb_token", ""); // קוראים את הטוקן מהפלאש
  prefs.end();

  // האזנה לאירועי התנתקות WiFi לזיהוי קוד הניתוק החומרתי המדויק
  WiFiEventId_t txDisconnectEventId = WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info)
                                                   {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED)
    {
      uint8_t r = info.wifi_sta_disconnected.reason;
      Serial.printf("\n[WIFI EVENT] Disconnect Reason %d: %s\n", r, getWifiDisconnectReasonName(r));
    } });

  delay(150); // השהיית התייצבות מתח ביציאה משינה
  WiFi.mode(WIFI_STA);
  delay(100); // מאפשר למשימת ה-WiFi ב-FreeRTOS לעלות ולהתייצב בצורה נקייה
  WiFi.setSleep(false);
  WiFi.setTxPower(C3_WIFI_TX_POWER);
  delay(50);

  // דגימת מתח סוללה תחת עומס רדיו (RF Load Sag) - מאבחן האם הסוללה קורסת בעת שידור
  float batt_under_load = readBatteryVoltage();
  Serial.printf("[BATT-LOAD] Battery voltage with WiFi Modem ON: %.2f V (Sag: %+.2f V)\n",
                batt_under_load, batt_under_load - current_battery_voltage);

  Serial.printf("[WIFI] Connecting to SSID: '%s'...", ssid.c_str());
  WiFi.begin(ssid.c_str(), pass.c_str());

  uint32_t start_time = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start_time < 15000)
  {
    delay(100);
    Serial.print(".");
  }
  Serial.println();

  // ניסיון WiFi שני מיידי אם הראשון נכשל
  if (WiFi.status() != WL_CONNECTED)
  {
    Serial.printf("[WIFI] First attempt failed (Status: %s). Retrying in 500ms...\n", getWiFiStatusName(WiFi.status()));
    WiFi.disconnect(true);
    delay(500);
    WiFi.begin(ssid.c_str(), pass.c_str());
    start_time = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start_time < 10000)
    {
      delay(100);
      Serial.print(".");
    }
    Serial.println();
  }

  if (WiFi.status() == WL_CONNECTED)
  {
    Serial.printf("[WIFI SUCCESS] Connected in %lu ms! IP: %s | GW: %s | DNS: %s | Ch: %d | RSSI: %d dBm\n",
                  millis() - start_time,
                  WiFi.localIP().toString().c_str(),
                  WiFi.gatewayIP().toString().c_str(),
                  WiFi.dnsIP().toString().c_str(),
                  WiFi.channel(),
                  WiFi.RSSI());

    // בדיקת פענוח כתובת DNS יזומה עבור DuckDNS
    IPAddress serverIp;
    uint32_t dns_start = millis();
    Serial.printf("[DNS] Resolving '%s' via DNS %s...\n", mqtt_server, WiFi.dnsIP().toString().c_str());
    if (WiFi.hostByName(mqtt_server, serverIp))
    {
      Serial.printf("[DNS SUCCESS] '%s' -> %s (took %lu ms)\n",
                    mqtt_server, serverIp.toString().c_str(), millis() - dns_start);
    }
    else
    {
      Serial.printf("[DNS FAILED] Could not resolve '%s'! (Check router DNS / NAT Loopback / DuckDNS)\n", mqtt_server);
    }

    // סנכרון שעון רשת NTP
    syncNtpTime();
    uint32_t current_real_sec = getRtcSeconds();

    espClient.setInsecure();                 // מאפשר חיבור מוצפן ללא בדיקת תעודת SSL קפדנית
    mqttClient.setServer(mqtt_server, 8883); // מעבר לפורט MQTTS מאובטח
    mqttClient.setBufferSize(8192);          // הגדלת באפר PubSubClient ל-8KB להכיל מעל 48 שעות של נתונים (Batch JSON)

    Serial.printf("[TLS] Pre-connect Free Heap: %u bytes (Max Alloc: %u bytes)\n",
                  (unsigned int)ESP.getFreeHeap(), (unsigned int)ESP.getMaxAllocHeap());

    // ניסיון חיבור לשרת (משתמשים בטוקן שנשמר בזיכרון, או ב-MAC כגיבוי חירום)
    String active_token = (tb_token != "") ? tb_token : getMacAddress();
    if (tb_token != "")
    {
      Serial.printf("[MQTT] Connecting to %s:8883 with Token: %s...%s (Len: %d)\n",
                    mqtt_server,
                    active_token.substring(0, 4).c_str(),
                    active_token.substring(active_token.length() > 4 ? active_token.length() - 4 : 0).c_str(),
                    active_token.length());
    }
    else
    {
      Serial.printf("[MQTT WARNING] 'tb_token' is EMPTY in NVS! Falling back to MAC Address: %s\n", active_token.c_str());
    }

    bool mqtt_connected = mqttClient.connect("SmartMeter_ESP32", active_token.c_str(), NULL);

    // ניסיון MQTT שני מיידי אם הראשון נכשל
    if (!mqtt_connected)
    {
      int rc = mqttClient.state();
      Serial.printf("[MQTT ERROR] First attempt failed! rc = %d (%s). Retrying in 1s...\n",
                    rc, getMqttStateName(rc));
      espClient.stop();
      delay(1000);
      espClient.setInsecure();
      mqtt_connected = mqttClient.connect("SmartMeter_ESP32", active_token.c_str(), NULL);
      if (!mqtt_connected)
      {
        rc = mqttClient.state();
        Serial.printf("[MQTT ERROR] Retry failed! rc = %d (%s). Records retained in RTC buffer.\n",
                      rc, getMqttStateName(rc));
      }
    }

    if (mqtt_connected)
    {
      // 5. בניית מערך JSON לשידור מרוכז לפי הפורמט הרשמי של ThingsBoard (ts במאיות/מילישניות)
      String payload = "[";
      for (uint8_t i = 0; i < rtc_records_count; i++)
      {
        uint32_t rec_sec = rtc_records[i].ts_epoch_sec;
        // אם הרשומה נוצרה לפני סנכרון ראשוני עם NTP, מנרמלים לאחור לפי השעה הנוכחית ומרווח הדגימה
        if (rec_sec < 1700000000 && current_real_sec >= 1700000000)
        {
          rec_sec = current_real_sec - ((rtc_records_count - 1 - i) * TIME_TO_SLEEP_SEC);
        }

        // חותמת זמן במילישניות (13 ספרות - פורמט רשמי של ThingsBoard)
        String ts_ms = String(rec_sec) + "000";

        payload += "{\"ts\":";
        payload += ts_ms;
        payload += ",\"values\":{";
        payload += "\"total_kwh\":";
        payload += String(rtc_records[i].total_kwh, 3);
        payload += ",\"avg_power_watts\":";
        payload += String(rtc_records[i].avg_power_watts, 1);
        payload += ",\"battery_voltage\":";
        payload += String(rtc_records[i].battery_voltage, 2);

        // ברשומה העדכנית ביותר מצרפים התראות או טריגרים
        if (i == rtc_records_count - 1)
        {
          if (is_manual)
          {
            payload += ",\"manual_trigger\":true";
          }
          if (pending_power_loss_alert)
          {
            payload += ",\"alert\":\"power_loss_detected\"";
            pending_power_loss_alert = false;
          }
        }
        payload += "}}";

        if (i < rtc_records_count - 1)
        {
          payload += ",";
        }
      }
      payload += "]";

      Serial.printf("[PAYLOAD] Generated JSON size: %d bytes | Buffer Limit: %d bytes | Records: %d\n",
                    payload.length(), mqttClient.getBufferSize(), rtc_records_count);
      if (payload.length() >= (size_t)(mqttClient.getBufferSize() - 100))
      {
        Serial.println("[PAYLOAD WARNING] Payload is dangerously close to or exceeding MQTT buffer size!");
      }

      // שידור כל הנתונים המרוכזים ב-Publish יחיד
      bool pub_ok = mqttClient.publish("v1/devices/me/telemetry", payload.c_str());
      uint32_t flush_time = millis();
      while (millis() - flush_time < 500)
      {
        mqttClient.loop();
        delay(10);
      }

      if (pub_ok)
      {
        Serial.printf("[ThingsBoard] Batch TX SUCCESS! %d records sent (%d bytes). Total kWh: %.3f\n",
                      rtc_records_count, payload.length(), total_kwh);
        rtc_records_count = 0; // איפוס הבאפר לאחר שהשידור הצליח!
        last_successful_tx_epoch_sec = now_sec;
      }
      else
      {
        int rc = mqttClient.state();
        Serial.printf("[ThingsBoard ERROR] Publish failed! rc = %d (%s) | Buffer: %d | Payload: %d bytes\n",
                      rc, getMqttStateName(rc), mqttClient.getBufferSize(), payload.length());
      }

      mqttClient.disconnect();
      delay(50);
    }
    else
    {
      int rc = mqttClient.state();
      Serial.printf("[ThingsBoard ERROR] Connection failed! rc = %d (%s). Records retained in RTC buffer.\n",
                    rc, getMqttStateName(rc));
    }
  }
  else
  {
    wl_status_t st = WiFi.status();
    Serial.printf("[WIFI ERROR] Connection failed! Final Status: %d (%s). Records retained in RTC buffer.\n",
                  st, getWiFiStatusName(st));
  }

  WiFi.removeEvent(txDisconnectEventId);
  espClient.stop();
  delay(50);
  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_OFF);
}
*/

// ============================================================
// לוגיקה פשוטה: שמירת פולסים לפלאש כל שעה + שידור יומי (פעם ב-24 שעות) או ידני
// משדר: total_kwh, battery_voltage ודגל power_loss_detected (ללא NTP - שרת TB חותם זמן)
// ============================================================
void sendDailyOrManualData(bool is_manual = false)
{
  uint32_t saved_pulses = pulse_count;
  uint32_t now_sec = getRtcSeconds();

  // 1. שמירת מונה הפולסים לפלאש (תמיד בשמירה השעתית, וגם בשידור ידני כדי לא לאבד פולסים)
  prefs.begin("power_meter", false);
  prefs.putULong("pulses", saved_pulses);
  prefs.end();

  if (!is_manual)
  {
    last_sync_epoch_sec = now_sec;
    hourly_save_count++;
    updateRtcBackup();
    Serial.printf("[FLASH] Saved pulse count: %lu | Hourly cycle: %u/%u\n",
                  (unsigned long)saved_pulses, hourly_save_count, (unsigned int)DAILY_TX_HOURS_TARGET);

    // אם טרם חלפו 24 שעות - חוזרים לשינה עמוקה מיד מבלי להפעיל Wi-Fi כלל!
    if (hourly_save_count < DAILY_TX_HOURS_TARGET)
    {
      Serial.printf("[SAMPLE] Cycle %u/%u saved to Flash. Sleeping without WiFi!\n",
                    hourly_save_count, (unsigned int)DAILY_TX_HOURS_TARGET);
      return;
    }
  }
  else
  {
    Serial.printf("\n[MANUAL] Manual/Boot transmission triggered (Pulses: %lu saved). 24h counter preserved (%u/%u)!\n",
                  (unsigned long)saved_pulses, hourly_save_count, (unsigned int)DAILY_TX_HOURS_TARGET);
  }

  // 2. דגימת מתח סוללה במצב מנוחה (לפני הפעלת מודם ה-Wi-Fi)
  current_battery_voltage = readBatteryVoltage();
  last_battery_voltage = current_battery_voltage;
  Serial.printf("[BATT-IDLE] Battery voltage (idle, WiFi OFF): %.2f V\n", current_battery_voltage);

  // 3. הכנת חיבור Wi-Fi ושידור ל-ThingsBoard
  Serial.println("\n[ThingsBoard] Initiating WiFi transmission...");
  bool tx_succeeded = false;

  String ssid, pass, tb_token;
  prefs.begin("power_meter", true);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  tb_token = prefs.getString("tb_token", "");
  prefs.end();

  // האזנה לאירועי התנתקות WiFi לזיהוי קוד הניתוק החומרתי המדויק
  WiFiEventId_t txDisconnectEventId = WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info)
                                                   {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED)
    {
      uint8_t r = info.wifi_sta_disconnected.reason;
      Serial.printf("\n[WIFI EVENT] Disconnect Reason %d: %s\n", r, getWifiDisconnectReasonName(r));
    } });

  delay(150); // השהיית התייצבות מתח ביציאה משינה
  WiFi.mode(WIFI_STA);
  delay(100);
  WiFi.setSleep(false);
  WiFi.setTxPower(C3_WIFI_TX_POWER);
  delay(50);

  // דגימת מתח סוללה תחת עומס רדיו (RF Load Sag)
  float batt_under_load = readBatteryVoltage();
  Serial.printf("[BATT-LOAD] Battery voltage with WiFi Modem ON: %.2f V (Sag: %+.2f V)\n",
                batt_under_load, batt_under_load - current_battery_voltage);

  Serial.printf("[WIFI] Connecting to SSID: '%s'...", ssid.c_str());
  WiFi.begin(ssid.c_str(), pass.c_str());

  uint32_t start_time = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start_time < 15000)
  {
    delay(100);
    Serial.print(".");
  }
  Serial.println();

  // ניסיון WiFi שני מיידי אם הראשון נכשל
  if (WiFi.status() != WL_CONNECTED)
  {
    Serial.printf("[WIFI] First attempt failed (Status: %s). Retrying in 500ms...\n", getWiFiStatusName(WiFi.status()));
    WiFi.disconnect(true);
    delay(500);
    WiFi.begin(ssid.c_str(), pass.c_str());
    start_time = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start_time < 10000)
    {
      delay(100);
      Serial.print(".");
    }
    Serial.println();
  }

  if (WiFi.status() == WL_CONNECTED)
  {
    Serial.printf("[WIFI SUCCESS] Connected in %lu ms! IP: %s | GW: %s | DNS: %s | Ch: %d | RSSI: %d dBm\n",
                  millis() - start_time,
                  WiFi.localIP().toString().c_str(),
                  WiFi.gatewayIP().toString().c_str(),
                  WiFi.dnsIP().toString().c_str(),
                  WiFi.channel(),
                  WiFi.RSSI());

    espClient.setInsecure();
    mqttClient.setServer(mqtt_server, 8883);

    String active_token = (tb_token != "") ? tb_token : getMacAddress();
    if (tb_token != "")
    {
      Serial.printf("[MQTT] Connecting to %s:8883 with Token: %s...%s (Len: %d)\n",
                    mqtt_server,
                    active_token.substring(0, 4).c_str(),
                    active_token.substring(active_token.length() > 4 ? active_token.length() - 4 : 0).c_str(),
                    active_token.length());
    }
    else
    {
      Serial.printf("[MQTT WARNING] 'tb_token' is EMPTY in NVS! Falling back to MAC Address: %s\n", active_token.c_str());
    }

    bool mqtt_connected = mqttClient.connect("SmartMeter_ESP32", active_token.c_str(), NULL);

    // ניסיון MQTT שני מיידי אם הראשון נכשל
    if (!mqtt_connected)
    {
      int rc = mqttClient.state();
      Serial.printf("[MQTT ERROR] First attempt failed! rc = %d (%s). Retrying in 1s...\n",
                    rc, getMqttStateName(rc));
      espClient.stop();
      delay(1000);
      espClient.setInsecure();
      mqtt_connected = mqttClient.connect("SmartMeter_ESP32", active_token.c_str(), NULL);
      if (!mqtt_connected)
      {
        rc = mqttClient.state();
        Serial.printf("[MQTT ERROR] Retry failed! rc = %d (%s).\n", rc, getMqttStateName(rc));
      }
    }

    if (mqtt_connected)
    {
      // קריאת המונה העדכנית ביותר (כולל פולסים שאולי נקלטו תוך כדי ההתחברות ל-WiFi)
      uint32_t latest_pulses = pulse_count;
      if (latest_pulses != saved_pulses)
      {
        prefs.begin("power_meter", false);
        prefs.putULong("pulses", latest_pulses);
        prefs.end();
      }
      double total_kwh = initial_kwh_rtc + ((double)latest_pulses / (double)pulses_per_kwh_rtc);

      // בניית JSON פשוט ללא חותמת זמן (ThingsBoard מוסיף חותמת זמן אוטומטית בקבלה) — 2 ספרות אחרי הנקודה
      String payload = "{";
      payload += "\"total_kwh\":" + formatKwh2(total_kwh);
      payload += ",\"battery_voltage\":" + String(current_battery_voltage, 2);
      if (pending_power_loss_alert)
      {
        payload += ",\"alert\":\"power_loss_detected\"";
      }
      payload += "}";

      Serial.printf("[PAYLOAD] Generated JSON (%d bytes): %s\n", payload.length(), payload.c_str());

      bool pub_ok = mqttClient.publish("v1/devices/me/telemetry", payload.c_str());
      uint32_t flush_time = millis();
      while (millis() - flush_time < 500)
      {
        mqttClient.loop();
        delay(10);
      }

      if (pub_ok)
      {
        tx_succeeded = true;
        Serial.printf("[ThingsBoard] TX SUCCESS! Total kWh: %.2f | Batt: %.2fV\n",
                      total_kwh, current_battery_voltage);

        // איפוס דגל נפילת המתח מתבצע רק לאחר אישור שידור מוצלח
        if (pending_power_loss_alert)
        {
          pending_power_loss_alert = false;
          updateRtcBackup();
        }
      }
      else
      {
        int rc = mqttClient.state();
        Serial.printf("[ThingsBoard ERROR] Publish failed! rc = %d (%s)\n", rc, getMqttStateName(rc));
      }

      mqttClient.disconnect();
      delay(50);
    }
    else
    {
      int rc = mqttClient.state();
      Serial.printf("[ThingsBoard ERROR] Connection failed! rc = %d (%s).\n", rc, getMqttStateName(rc));
    }
  }
  else
  {
    wl_status_t st = WiFi.status();
    Serial.printf("[WIFI ERROR] Connection failed! Final Status: %d (%s).\n", st, getWiFiStatusName(st));
  }

  // ניהול מונה המחזורים השעתי (רק בשידור מתוזמן; שידור ידני/עלייה אינו משנה את המונה)
  if (!is_manual)
  {
    if (tx_succeeded)
    {
      hourly_save_count = 0;
      Serial.println("[SAMPLE] Daily TX complete. 24h counter reset to 0.");
    }
    else if (hourly_save_count <= DAILY_TX_HOURS_TARGET)
    {
      // כשל בשעה ה-24: משאירים על 24 כדי שיבוצע ניסיון נוסף אחד בדיוק בשעה ה-25
      Serial.printf("[SAMPLE] Daily TX failed at hour %u. One retry scheduled for hour %u.\n",
                    hourly_save_count, (unsigned int)(DAILY_TX_HOURS_TARGET + 1));
    }
    else
    {
      // כשל גם בניסיון החוזר בשעה ה-25: מאפסים ל-1 כדי להמתין עוד 23 שעות עד הניסיון היומי הבא
      hourly_save_count = (DAILY_TX_HOURS_TARGET > 1) ? 1 : 0;
      Serial.printf("[SAMPLE] Hour %u retry also failed. Waiting %u hours until next daily TX.\n",
                    (unsigned int)(DAILY_TX_HOURS_TARGET + 1),
                    (unsigned int)(DAILY_TX_HOURS_TARGET - hourly_save_count));
    }
    updateRtcBackup();
  }

  WiFi.removeEvent(txDisconnectEventId);
  espClient.stop();
  delay(50);
  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_OFF);
}

void prepareDeepSleep(bool verbose = true)
{
  disablePulseInterrupt();

  // הגנה: נעילת לד כבוי במהלך השינה למניעת זליגת זרם דרך הפין הצף
  digitalWrite(LED_PIN, HIGH);
  gpio_hold_en((gpio_num_t)LED_PIN);
  gpio_deep_sleep_hold_en();

  // הגנה: המתנה לשחרור כפתור האיפוס אם הוא עדיין לחוץ
  while (digitalRead(RESET_BUTTON) == LOW)
  {
    delay(10);
  }

  // הגנה: המתנה לשחרור כפתור שידור ידני (GPIO 5) אם הוא עדיין לחוץ
  while (digitalRead(MANUAL_TX_PIN) == LOW)
  {
    delay(10);
  }

  // הגנה: המתנה לסיום הפולס הפיזי אם הקו עדיין ב-LOW (מניעת התעוררות מיידית בלולאה)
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

  if (verbose)
  {
    Serial.printf("[SLEEP] Entering deep sleep for %llu seconds (%llu minutes), on pulse, or on button press...\n",
                  remaining_us / 1000000ULL, (remaining_us / 1000000ULL) / 60ULL);
  }

  // 1. התעוררות מפולס המונה ומכפתור שידור ידני (GPIO 4 + GPIO 5)
  pinMode(PULSE_PIN, INPUT_PULLUP);
  pinMode(MANUAL_TX_PIN, INPUT_PULLUP);
  esp_deep_sleep_enable_gpio_wakeup((1ULL << PULSE_PIN) | (1ULL << MANUAL_TX_PIN), ESP_GPIO_WAKEUP_GPIO_LOW);

  // 2. התעוררות מטיימר שעה
  esp_sleep_enable_timer_wakeup(remaining_us);

#ifdef ENABLE_SERIAL_DEBUG
  if (verbose)
  {
    Serial.flush();
    delay(10);
  }
#endif
  esp_deep_sleep_start();
}

void performProvisioningAndUserSetup(String ssid, String pass)
{
  Serial.println("\n[PROVISION] Starting auto-provisioning process...");

  WiFi.disconnect(true);
  delay(150);
  WiFi.mode(WIFI_STA);
  delay(50);
  WiFi.setSleep(false);
  WiFi.setTxPower(C3_WIFI_TX_POWER); // עוצמת שידור מיוצבת (8.5dBm) למניעת נפילות מתח ב-C3 Super Mini

  // האזנה לאירועי התנתקות כדי לזהות סיבה מדויקת (סיסמה שגויה / רשת לא נמצאה)
  WiFiEventId_t disconnectEventId = WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info)
                                                 {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED)
    {
      uint8_t r = info.wifi_sta_disconnected.reason;
      Serial.printf("\n[WIFI EVENT] Disconnect Reason %d: %s\n", r, getWifiDisconnectReasonName(r));
    } });

  String mac = getMacAddress();
  Serial.printf("[PROVISION] Connecting to SSID: '%s' | Password: '%s' | MAC: %s\n",
                ssid.c_str(), pass.c_str(), mac.c_str());
  WiFi.begin(ssid.c_str(), pass.c_str());

  Serial.print("[PROVISION] Connecting to WiFi");
  uint32_t start_time = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start_time < 20000)
  {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED)
  {
    Serial.println("[PROVISION] WiFi connected successfully!");
    Serial.printf("[PROVISION] IP Address: %s | Signal (RSSI): %d dBm\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    String mac = getMacAddress();
    espClient.setInsecure();                 // מאפשר חיבור מוצפן ללא בדיקת תעודת SSL קפדנית
    mqttClient.setServer(mqtt_server, 8883); // מעבר לפורט MQTTS מאובטח
    // הגדרת הפונקציה שתופסת את התשובה מהשרת
    provisioned_token = "";
    token_received = false;
    mqttClient.setCallback(mqttProvisionCallback);

    // 1. שליחת בקשת הקצאה (Provisioning)
    Serial.println("[PROVISION] Attempting MQTT connection for provisioning...");
    String provClientId = "Prov_" + mac;
    if (mqttClient.connect(provClientId.c_str(), "provision", ""))
    {
      Serial.println("[PROVISION] Connected! Subscribing to /provision/response...");
      mqttClient.subscribe("/provision/response");

      // שים לב: הסרנו את האובייקט שמכריח שימוש ב-MAC, כדי שהשרת ייצר טוקן בעצמו
      String provPayload = "{\"deviceName\":\"" + mac + "\",\"provisionDeviceKey\":\"" + String(provision_key) + "\",\"provisionDeviceSecret\":\"" + String(provision_secret) + "\"}";

      mqttClient.publish("/provision/request", provPayload.c_str());
      Serial.println("[PROVISION] Provision request sent. Waiting for secure token...");

      // ממתינים עד שהטוקן יתקבל מהשרת (עד 8 שניות)
      uint32_t wait_start = millis();
      while (!token_received && millis() - wait_start < 8000)
      {
        mqttClient.loop();
        delay(10);
      }
      mqttClient.disconnect();
      delay(50);
      espClient.stop();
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
      double start_kwh = readStartKwhFromPrefs(prefs);
      prefs.end();

      // 2. שליחת פרטי הלקוח ל-Attributes בעזרת הטוקן החדש שקיבלנו!
      Serial.println("[PROVISION] Attempting to connect to send attributes with New Token...");
      if (mqttClient.connect("SmartMeter_ESP32", provisioned_token.c_str(), NULL))
      {
        String attrPayload = "{\"email\":\"" + email + "\",\"label\":\"" + meter_name + "\", \"last_month_read\":" + formatKwh2(start_kwh) + "}";
        Serial.println("[PROVISION] Sending Attributes Payload: " + attrPayload);

        mqttClient.publish("v1/devices/me/attributes", attrPayload.c_str());
        Serial.println("[PROVISION] Customer Attributes sent to ThingsBoard successfully.");

        delay(1000);
        mqttClient.disconnect();
        delay(50);
        espClient.stop();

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
    wl_status_t st = WiFi.status();
    Serial.printf("[PROVISION] FAILED to connect to WiFi! Status: %d (%s)\n", st, getWiFiStatusName(st));

    // עצירת ניסיונות החיבור הפעילים ברקע כדי לאפשר לסריקה לרוץ באופן תקין
    WiFi.disconnect(true);
    delay(200);
    WiFi.mode(WIFI_STA);
    delay(100);

    // סריקת רשתות 2.4GHz כדי לאתר האם הרשת בכלל נקלטת על ידי הבקר
    Serial.println("[PROVISION] Scanning for visible 2.4GHz WiFi networks nearby...");
    int n = WiFi.scanNetworks(false, false);
    if (n < 0)
    {
      Serial.printf("[PROVISION] WiFi scan failed with code %d. Retrying...\n", n);
      delay(300);
      n = WiFi.scanNetworks(false, false);
    }

    if (n <= 0)
    {
      Serial.println("[PROVISION] No 2.4GHz networks found! (Check distance to router / antenna)");
    }
    else
    {
      Serial.printf("[PROVISION] Found %d visible 2.4GHz network(s):\n", n);
      bool target_found = false;
      for (int i = 0; i < n; ++i)
      {
        bool match = (WiFi.SSID(i) == ssid);
        if (match)
          target_found = true;
        Serial.printf("  [%d] '%s' (%d dBm, Ch %d) %s\n",
                      i + 1, WiFi.SSID(i).c_str(), WiFi.RSSI(i), WiFi.channel(i),
                      match ? "<-- [TARGET MATCH]" : "");
      }
      if (!target_found)
      {
        Serial.printf("[PROVISION] WARNING: Target SSID '%s' was NOT found in 2.4GHz scan!\n", ssid.c_str());
        Serial.println("[PROVISION] Note: ESP32-C3 only supports 2.4GHz WiFi. If your router is 5GHz-only or out of range, it cannot connect.");
      }
      WiFi.scanDelete();
    }
  }

  WiFi.removeEvent(disconnectEventId);
  espClient.stop();
  delay(50);
  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_OFF);
}

bool syncNewAttributes()
{
  Serial.println("[SYNC] Syncing new attributes to ThingsBoard...");
  String ssid, pass, tb_token, email, meter_name;
  double start_kwh;
  bool sync_ok = false;

  prefs.begin("power_meter", true);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  tb_token = prefs.getString("tb_token", "");
  email = prefs.getString("email", "");
  meter_name = prefs.getString("meter_name", "");
  start_kwh = readStartKwhFromPrefs(prefs);
  prefs.end();

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower(C3_WIFI_TX_POWER);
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
      String attrPayload = "{\"email\":\"" + email + "\",\"label\":\"" + meter_name + "\", \"last_month_read\":" + formatKwh2(start_kwh) + "}";
      mqttClient.publish("v1/devices/me/attributes", attrPayload.c_str());

      delay(500);
      mqttClient.disconnect();
      delay(50);
      espClient.stop();
      Serial.println("[SYNC] Attributes updated successfully.");
      sync_ok = true;

      // איפוס הדגל כדי לא לשדר שוב בהדלקות הבאות
      prefs.begin("power_meter", false);
      prefs.putBool("need_attr_sync", false);
      prefs.end();
    }
    else
    {
      int rc = mqttClient.state();
      Serial.printf("[SYNC ERROR] Failed to connect! rc = %d (%s)\n", rc, getMqttStateName(rc));
    }
  }
  else
  {
    Serial.printf("[SYNC ERROR] WiFi connection timed out! Status: %s\n", getWiFiStatusName(WiFi.status()));
  }
  espClient.stop();
  delay(50);
  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_OFF);
  return sync_ok;
}

void setup()
{
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0); // ביטול ה-Brownout Detector למניעת אתחול מקפיצות צריכה ב-ESP32-C3 Super Mini

  // שחרור נעילת הפינים מהשינה העמוקה והגדרת מצבי הפינים
  gpio_hold_dis((gpio_num_t)LED_PIN);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH); // כיבוי הלד ב-ESP32-C3 Super Mini (פועל ב-Active LOW)
  pinMode(RESET_BUTTON, INPUT_PULLUP);
  pinMode(PULSE_PIN, INPUT_PULLUP);
  pinMode(MANUAL_TX_PIN, INPUT_PULLUP);
  pinMode(BATTERY_ADC_PIN, INPUT);

  mqttClient.setBufferSize(8192); // הגדלת הבאפר ל-8KB להכיל מעל 48 שעות של נתונים מרוכזים (Batch JSON)

  esp_sleep_wakeup_cause_t wakeup_reason = esp_sleep_get_wakeup_cause();

  // בדיקה מוקדמת: האם מדובר בהתעוררות שגרתית מפולס המונה?
  bool is_pulse_only = false;
  if (wakeup_reason == ESP_SLEEP_WAKEUP_GPIO)
  {
    uint64_t gpio_mask = esp_sleep_get_gpio_wakeup_status();
    bool is_manual_btn = ((gpio_mask & (1ULL << MANUAL_TX_PIN)) != 0) || (digitalRead(MANUAL_TX_PIN) == LOW);
    if (!is_manual_btn)
    {
      is_pulse_only = true;
    }
  }

  // בהתעוררות שגרתית מפולס - לא פותחים Serial ולא מדפיסים כלום כדי לא להציף את הלוג ולחסוך סוללה!
  if (!is_pulse_only)
  {
    Serial.begin(115200);
  }

  // בהדלקה ראשונית, ריסט או התעוררות מטיימר נמתין 100ms לייצוב המתח והתקשורת; בהתעוררות מפולס מדלגים לחלוטין לחסכון בסוללה!
  if (wakeup_reason == ESP_SLEEP_WAKEUP_UNDEFINED || wakeup_reason == ESP_SLEEP_WAKEUP_TIMER)
  {
    delay(100);
  }

  // דגימת מתח סוללה בהתעוררות משידור (טיימר, ריסט או הדלקה) לפני הפעלת ה-WiFi
  // בהתעוררות מפולס רגיל מדלגים לחלוטין כדי לא לבזבז זמן מעבד, עיכובים ואנרגיה!
  if (!is_pulse_only)
  {
    current_battery_voltage = readBatteryVoltage();
    last_battery_voltage = current_battery_voltage;

    // --- תוספת לדיבאגינג: סיבת ההתעוררות ומצב המערכת (מודפס רק בהתעוררות אמיתית ולא בפולסים!) ---
    esp_reset_reason_t reset_reason = esp_reset_reason();
    Serial.println("\n========================================================");
    Serial.printf("[SYSTEM DIAG] Wakeup Cause: %d | Reset Reason: %d (%s)\n",
                  wakeup_reason, reset_reason, getResetReasonName(reset_reason));
    Serial.printf("[SYSTEM DIAG] Free Heap: %u bytes | Max Alloc Block: %u bytes\n",
                  (unsigned int)ESP.getFreeHeap(), (unsigned int)ESP.getMaxAllocHeap());
    /* [LEGACY_BATCH_MODE]
    Serial.printf("[SYSTEM DIAG] Batches in RTC: %d/%d | Total Pulses: %lu\n",
                  rtc_records_count, (int)BATCH_TX_RECORDS_TARGET, (unsigned long)pulse_count);
    */
    Serial.printf("[SYSTEM DIAG] Daily TX Cycle: %u/%u hours | Total Pulses: %lu\n",
                  hourly_save_count, (unsigned int)DAILY_TX_HOURS_TARGET, (unsigned long)pulse_count);
    Serial.println("========================================================");
  }

  String ssid, pass;
  esp_reset_reason_t boot_reset_reason = esp_reset_reason();

  // 1. הדלקה ראשונית / לחיצה על RST / אתחול תוכנה אחרי שמירת הגדרות
  //    (איפוס יצרן מלא אפשרי אך ורק מתוך פורטל ההגדרות עם סיסמת מנהל למניעת התנגשות MAC ב-ThingsBoard)
  if (wakeup_reason == ESP_SLEEP_WAKEUP_UNDEFINED)
  {
    Serial.println("[BOOT] Power-on or Reset detected. Loading configuration...");
    bool rtc_survived = false;

    if (!loadConfiguration(ssid, pass, &rtc_survived))
    {
      // מכשיר חדש או לאחר איפוס יצרן ע"י מנהל - פתיחה מיידית של פורטל ההגדרות
      prefs.begin("power_meter", false);
      if (prefs.getBool("drd_armed", false))
      {
        prefs.putBool("drd_armed", false);
      }
      prefs.end();
      Serial.println("[BOOT] Configuration empty. Starting setup portal...");
      startSetupPortal();
    }
    else
    {
      // דריכת פסיקת החומרה מיד עם טעינת ההגדרות - ספירת פולסים רציפה גם בזמן חלון ה-3 שניות והחיבור ל-WiFi!
      enablePulseInterrupt();
      Serial.printf("[BOOT] Pulse interrupt armed immediately! Pulses: %lu (RTC survived: %s)\n",
                    (unsigned long)pulse_count, rtc_survived ? "YES" : "NO");

      // מנגנון Double-Reset (2 לחיצות על RST תוך 3 שניות -> כניסה לפורטל ההגדרות)
      // מופעל רק בריסט פיזי / הדלקה, ומדלג באתחול תוכנה יזום (ESP_RST_SW)
      if (boot_reset_reason != ESP_RST_SW)
      {
        prefs.begin("power_meter", false);
        bool drd_armed = prefs.getBool("drd_armed", false);

        if (drd_armed)
        {
          // לחיצה שנייה על RST בתוך חלון 3 השניות -> כניסה מיידית לפורטל ההגדרות!
          prefs.putBool("drd_armed", false);
          prefs.end();
          Serial.println("\n[DRD] Double-Reset (2x RST) detected! Opening Setup Portal...");
          digitalWrite(LED_PIN, HIGH);
          startSetupPortal();
        }
        else
        {
          // לחיצה ראשונה על RST / עליית מתח: הדלקת נורה קבועה ל-3 שניות לזיהוי לחיצה שנייה
          prefs.putBool("drd_armed", true);
          prefs.end();
          Serial.println("[DRD] LED steady ON for 3s — press RST a second time now to open Setup Portal...");
          digitalWrite(LED_PIN, LOW); // הדלקת לד קבוע (Active LOW)
          delay(DRD_WINDOW_MS);
          digitalWrite(LED_PIN, HIGH); // כיבוי הלד

          prefs.begin("power_meter", false);
          prefs.putBool("drd_armed", false);
          prefs.end();
        }
      }
      else
      {
        // אתחול תוכנה יזום (לאחר שמירת הגדרות או Timeout של הפורטל)
        prefs.begin("power_meter", false);
        if (prefs.getBool("drd_armed", false))
        {
          prefs.putBool("drd_armed", false);
        }
        prefs.end();
      }

      Serial.println("[BOOT] Configuration loaded successfully. Checking provisioning...");

      prefs.begin("power_meter", true);
      bool is_provisioned = prefs.getBool("is_provisioned", false);
      bool need_attr_sync = prefs.getBool("need_attr_sync", false);
      prefs.end();

      // האם העלייה היא בעקבות הגדרה ראשונית / עדכון מהפורטל
      bool is_intentional_setup = (!is_provisioned || need_attr_sync);

      if (!is_provisioned)
      {
        // מכשיר חדש שטרם הוקצה בשרת - דורש הקצאה מול ThingsBoard
        performProvisioningAndUserSetup(ssid, pass);

        prefs.begin("power_meter", true);
        is_provisioned = prefs.getBool("is_provisioned", false);
        prefs.end();

        if (!is_provisioned)
        {
          Serial.println("[BOOT] Provisioning failed! Halting system with rapid LED blink...");
          Serial.println("[BOOT] Press RST twice (2x RST) to reopen the setup portal and check network details.");
          // הבהוב מהיר ורציף לחיווי שגיאת חיבור (2 לחיצות על RST יפתחו מחדש את הפורטל)
          while (true)
          {
            digitalWrite(LED_PIN, HIGH);
            delay(100);
            digitalWrite(LED_PIN, LOW);
            delay(100);
          }
        }
      }
      else if (need_attr_sync)
      {
        // מכשיר שכבר הוקצה ועבר עדכון פרטים/רשת בפורטל
        bool sync_ok = syncNewAttributes();
        if (!sync_ok)
        {
          if (boot_reset_reason == ESP_RST_SW)
          {
            // החיבור לרשת החדשה נכשל מיד לאחר שמירה בפורטל:
            // מהבהבים מהר למשך 2 דקות לחיווי ללקוח (2 לחיצות על RST יפתחו שוב את הפורטל),
            // ואז חוזרים אוטומטית לשינה עמוקה כדי להגן על הסוללה!
            Serial.println("[BOOT] WiFi/Attribute sync failed after portal save! Rapid LED blink for 2 minutes before Deep Sleep...");
            uint32_t blink_start = millis();
            while (millis() - blink_start < WIFI_ERR_BLINK_LIMIT_MS)
            {
              digitalWrite(LED_PIN, HIGH);
              delay(100);
              digitalWrite(LED_PIN, LOW);
              delay(100);
            }
            digitalWrite(LED_PIN, HIGH);
          }
          if (last_sync_epoch_sec == 0)
          {
            last_sync_epoch_sec = getRtcSeconds();
          }
          prepareDeepSleep(true);
          return;
        }
      }

      // במידה והעלייה אינה מהגדרה/עדכון יזום בפורטל:
      // - בניתוק מתח או בלחיצה בודדת על RST שלא הסתיימו בפתיחת הפורטל (boot_reset_reason != ESP_RST_SW):
      //   שומרים בזיכרון את הדגל pending_power_loss_alert כדי שישודר בשידור הבא (היומי או הידני) וחוזרים מיד לשינה עמוקה ללא הפעלת Wi-Fi!
      // - בחזרה מ-Timeout של הפורטל (ESP_RST_SW): חוזרים מיד לשינה עמוקה מבלי להרים דגל נפילת מתח חדש.
      if (!is_intentional_setup)
      {
        if (boot_reset_reason != ESP_RST_SW)
        {
          pending_power_loss_alert = true;
          updateRtcBackup();
          Serial.println("[BOOT] Power disconnect / single RST detected (no portal opened). Saved power_loss_detected flag for next TX & sleeping without WiFi!");
        }
        else
        {
          Serial.println("[BOOT] Portal timeout restart recovered. Returning directly to Deep Sleep without WiFi!");
        }

        if (last_sync_epoch_sec == 0)
        {
          last_sync_epoch_sec = getRtcSeconds();
        }
        prepareDeepSleep(true);
        return;
      }

      Serial.println("[BOOT] Intentional setup/update complete. Sending initial telemetry...");
      pending_power_loss_alert = false;
      updateRtcBackup();
      last_sync_epoch_sec = getRtcSeconds();
      enablePulseInterrupt();
      sendDailyOrManualData(true); // שידור ראשוני מיד לאחר סיום הגדרה/עדכון בפורטל
    }
  }

  // 2. התעוררות עקב פולס פיזי מהמונה או לחיצה על כפתור שידור ידני (GPIO 5)
  else if (wakeup_reason == ESP_SLEEP_WAKEUP_GPIO)
  {
    uint64_t gpio_mask = esp_sleep_get_gpio_wakeup_status();
    bool is_manual_btn = ((gpio_mask & (1ULL << MANUAL_TX_PIN)) != 0) || (digitalRead(MANUAL_TX_PIN) == LOW);

    if (is_manual_btn)
    {
      Serial.println("\n[SYSTEM] Woke up by Manual TX Button (GPIO 5)!");
      enablePulseInterrupt(); // דריכת הפסיקה מיד כדי לתפוס פולסים של המונה בזמן השידור
      /* [LEGACY_BATCH_MODE] sendHourlyData(true); // שידור ידני מרוכז מיידי ללא שיבוש המחזור השעתי */
      sendDailyOrManualData(true); // שידור ידני מיידי ללא איפוס מונה ה-24 שעות
    }
    else
    {
      enablePulseInterrupt(); // דריכת הפסיקה לפני ההמתנה כדי לא לפספס פולסים עוקבים
      pulse_count++;
      updateRtcBackup();
      // digitalWrite(LED_PIN, LOW); // בוטל לצורך חיסכון באנרגיה

      // [חיסכון בסוללה]: הדפסת פולסים בזמן אמת הושמה בהערה כדי לחסוך עבודת מעבד וחישובי float בכל פולס.
      // להחזרה מהירה לבדיקות ודיבאגינג: הסר את ה-/* וה-*/ שסביב השורות הבאות:
      /*
      float current_total_kwh = initial_kwh_rtc + ((float)pulse_count / (float)pulses_per_kwh_rtc);
      Serial.printf("\n[PULSE DETECTED] -> Pulses: %lu | Total: %.3f kWh\n",
                    (unsigned long)pulse_count,
                    current_total_kwh);
      Serial.flush();
      */

      uint32_t settle_start = millis();
      while (digitalRead(PULSE_PIN) == LOW && millis() - settle_start < 200)
      {
        delay(5);
      }

      // איפוס חלון הסינון לאחר שהרעש הפיזי הסתיים בפועל
      last_isr_millis = millis();

      // בדיקה האם חלפה שעה מלאה
      uint32_t now_sec = getRtcSeconds();
      if (now_sec >= last_sync_epoch_sec && (now_sec - last_sync_epoch_sec >= TIME_TO_SLEEP_SEC))
      {
        Serial.begin(115200);
        /* [LEGACY_BATCH_MODE] sendHourlyData(); */
        sendDailyOrManualData(false);
        prepareDeepSleep(true);
      }
      else
      {
        prepareDeepSleep(false); // פולס שגרתי - חזרה לשינה ללא אף הדפסה ב-UART (חיסכון בסוללה ומניעת הצפת הלוג)!
      }
      return;
    }
  }

  // 4. התעוררות מטיימר שעה מלאה
  else if (wakeup_reason == ESP_SLEEP_WAKEUP_TIMER)
  {
    Serial.println("\n[TIMER] Hourly wakeup triggered.");
    enablePulseInterrupt();
    /* [LEGACY_BATCH_MODE] sendHourlyData(); */
    sendDailyOrManualData(false);
  }

  // חזרה מידית לשינה עמוקה (עבור הדלקה, כפתור ידני או טיימר)
  prepareDeepSleep(true);
}

void loop()
{
}