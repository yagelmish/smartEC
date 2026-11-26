#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include "LittleFS.h"
#include "esp_pm.h"
#include "secrets.h"

// ==============================================================================
// הגדרות חומרה ופינים עבור ה-Logger (ESP32-C3 נוסף)
// ==============================================================================
#define SNIFFER_RX_PIN 7  // פין קליטה - יחובר לפין TX (GPIO 21) של בקר המונה
#define SNIFFER_TX_PIN -1 // אין צורך בשידור
#define LED_PIN 8         // לד מובנה (Active LOW ב-ESP32-C3 SuperMini)
#define AP_TOGGLE_BTN 9   // כפתור BOOT להפעלת/כיבוי שרת ה-WiFi לצפייה בסמארטפון

#define LOG_FILE_PATH "/uart_log.txt"
#define MAX_LOG_FILE_SIZE (1500 * 1024) // מקסימום 1.5MB לקובץ הלוג בפלאש

// ==============================================================================
// משתנים גלובליים
// ==============================================================================
HardwareSerial SnifferSerial(1); // שימוש ב-UART1 כדי להשאיר את ה-USB פנוי למחשב
WebServer server(80);

bool wifi_ap_active = false;
uint32_t ap_start_millis = 0;
const uint32_t AP_TIMEOUT_MS = 180000; // כיבוי אוטומטי של ה-WiFi אחרי 3 דקות לחסכון בסוללה

uint32_t session_count = 0;
uint32_t last_rx_char_time = 0;
bool session_open = false;

// באפר זמני ב-RAM לאגירת כל תווי הסשן לפני החלטת סינון וכתיבה לפלאש
String current_session_text = "";

// ==============================================================================
// פונקציות סינון חכמות (Smart Filter)
// ==============================================================================
// בדיקה האם הסשן מכיל נתוני אפליקציה אמיתיים ולא רק רעש אתחול של ה-Bootloader
bool isUsefulLogSession(const String &text)
{
  return (text.indexOf("[SYSTEM") >= 0 ||
          text.indexOf("[BATCH TX]") >= 0 ||
          text.indexOf("[WIFI") >= 0 ||
          text.indexOf("[ThingsBoard") >= 0 ||
          text.indexOf("[DNS") >= 0 ||
          text.indexOf("[MQTT") >= 0 ||
          text.indexOf("[SAMPLE]") >= 0 ||
          text.indexOf("[BOOT]") >= 0 ||
          text.indexOf("[PROVISION]") >= 0 ||
          text.indexOf("[SYNC]") >= 0);
}

// ניקוי שורות רעש חומרתיות של ה-ROM Bootloader של Espressif (כגון rst:0x5, load:0x...)
String filterBootloaderNoise(const String &text)
{
  String clean = "";
  int start = 0;
  while (start < text.length())
  {
    int end = text.indexOf('\n', start);
    if (end < 0)
      end = text.length();
    String line = text.substring(start, end);
    line.trim();

    bool is_noise = line.startsWith("ESP-ROM:") ||
                    line.startsWith("Build:") ||
                    line.startsWith("rst:") ||
                    line.startsWith("boot:") ||
                    line.startsWith("SPIWP:") ||
                    line.startsWith("mode:") ||
                    line.startsWith("load:") ||
                    line.startsWith("entry ") ||
                    line.length() == 0;

    if (!is_noise)
    {
      clean += line + "\n";
    }
    start = end + 1;
  }
  return clean;
}

// ==============================================================================
// פונקציות ניהול זיכרון פלאש (LittleFS)
// ==============================================================================
void appendLog(const String &data)
{
  File file = LittleFS.open(LOG_FILE_PATH, FILE_APPEND);
  if (!file)
  {
    Serial.println("[LOGGER ERROR] Failed to open log file for appending!");
    return;
  }
  file.print(data);
  file.close();

  // בדיקת גודל קובץ כדי לא לחרוג ממגבלת הפלאש
  file = LittleFS.open(LOG_FILE_PATH, FILE_READ);
  if (file && file.size() > MAX_LOG_FILE_SIZE)
  {
    file.close();
    Serial.println("[LOGGER WARN] Log file reached 1.5MB. Archiving/Trimming...");
    LittleFS.rename(LOG_FILE_PATH, "/uart_log_old.txt");
  }
  else if (file)
  {
    file.close();
  }
}

void flushRamBuffer()
{
  // נשמר לתאימות ממשק ה-Web
}

String formatUptime()
{
  uint32_t sec = millis() / 1000;
  uint32_t days = sec / 86400;
  sec %= 86400;
  uint32_t hours = sec / 3600;
  sec %= 3600;
  uint32_t mins = sec / 60;
  sec %= 60;

  char buf[32];
  snprintf(buf, sizeof(buf), "%lud %02luh %02lum %02lus", days, hours, mins, sec);
  return String(buf);
}

// ==============================================================================
// ממשק Web לצפייה והורדת הלוגים דרך הסמארטפון/מחשב נייד ב-WiFi
// ==============================================================================
void handleRoot()
{
  flushRamBuffer();
  File file = LittleFS.open(LOG_FILE_PATH, FILE_READ);
  size_t file_size = file ? file.size() : 0;

  String html = "<!DOCTYPE html><html dir='rtl'><head><meta charset='UTF-8'>";
  html += "<meta name='viewport' content='width=device-width, initial-scale=1.0'>";
  html += "<title>SmartEC Diagnostic Logger</title>";
  html += "<style>";
  html += "body { font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, sans-serif; background: #121212; color: #e0e0e0; padding: 15px; margin: 0; }";
  html += "h1 { color: #4CAF50; font-size: 20px; }";
  html += ".info { background: #1e1e1e; padding: 10px; border-radius: 8px; margin-bottom: 12px; font-size: 14px; }";
  html += ".btn { display: inline-block; padding: 8px 14px; margin: 4px; background: #2196F3; color: white; text-decoration: none; border-radius: 6px; font-size: 14px; }";
  html += ".btn-danger { background: #f44336; }";
  html += ".btn-refresh { background: #4CAF50; }";
  html += "pre { background: #000; color: #00ff66; padding: 12px; border-radius: 8px; font-family: 'Consolas', monospace; font-size: 12px; max-height: 60vh; overflow-y: scroll; white-space: pre-wrap; word-wrap: break-word; text-align: left; direction: ltr; }";
  html += "</style></head><body>";
  html += "<h1>📡 SmartEC Diagnostic Sniffer</h1>";
  html += "<div class='info'>";
  html += "<b>זמן פעילות (Uptime):</b> " + formatUptime() + "<br>";
  html += "<b>מחזורי התעוררות שנלכדו:</b> " + String(session_count) + "<br>";
  html += "<b>גודל קובץ לוג:</b> " + String((float)file_size / 1024.0f, 1) + " KB<br>";
  html += "</div>";
  html += "<a href='/' class='btn btn-refresh'>🔄 רענן</a> ";
  html += "<a href='/download' class='btn'>📥 הורד לוג מלא (.txt)</a> ";
  html += "<a href='/clear' class='btn btn-danger' onclick='return confirm(\"האם למחוק את כל הלוגים?\")'>🗑️ מחק לוג</a>";
  html += "<h3>תוכן הלוג האחרון:</h3>";
  html += "<pre>";

  if (file && file_size > 0)
  {
    // אם הקובץ גדול מאוד, נציג בדפדפן את 40KB האחרונים כדי לא להעמיס על הדפדפן
    if (file_size > 40960)
    {
      file.seek(file_size - 40960);
      html += "[... חלקיק ישן הושמט, לחץ 'הורד לוג מלא' לראות הכל ...]\n\n";
    }
    while (file.available())
    {
      String line = file.readStringUntil('\n');
      line.replace("&", "&amp;");
      line.replace("<", "&lt;");
      line.replace(">", "&gt;");
      html += line + "\n";
    }
    file.close();
  }
  else
  {
    html += "אין עדיין נתונים בלוג.";
  }

  html += "</pre></body></html>";
  server.send(200, "text/html", html);
}

void handleDownload()
{
  flushRamBuffer();
  File file = LittleFS.open(LOG_FILE_PATH, FILE_READ);
  if (!file)
  {
    server.send(404, "text/plain", "Log file not found");
    return;
  }
  server.streamFile(file, "text/plain");
  file.close();
}

void handleClear()
{
  LittleFS.remove(LOG_FILE_PATH);
  current_session_text = "";
  session_count = 0;
  server.sendHeader("Location", "/");
  server.send(303);
}

void startWiFiAP()
{
  Serial.println("\n[LOGGER] Turning ON Wi-Fi Access Point...");

  // העלאת תדר המעבד ל-160MHz - קריטי עבור שידור יציב של Beacons ב-ESP32-C3 AP
  setCpuFrequencyMhz(160);

  digitalWrite(LED_PIN, LOW); // הדלקת לד חיווי מובנה (Active LOW)

  WiFi.disconnect(true);
  delay(50);
  WiFi.mode(WIFI_AP);
  delay(50);

  IPAddress apIP(192, 168, 4, 1);
  IPAddress gateway(192, 168, 4, 1);
  IPAddress subnet(255, 255, 255, 0);
  WiFi.softAPConfig(apIP, gateway, subnet);

  // פתיחת ה-AP בערוץ 1
  bool ok = WiFi.softAP("SmartEC-Logger-AP", SECRET_LOGGER_AP_PASS, 1, 0, 4);

  // הגדרה קריטית עבור ESP32-C3 SuperMini:
  // הורדת עוצמת השידור ל-8.5dBm (לאחר פתיחת ה-softAP)!
  // ב-SuperMini, עוצמה מקסימלית (19.5dBm) גורמת לעיוות RF חמור, רוויית אנטנה ונפילות מתח שמונעות מסמארטפונים לקלוט את הרשת.
  WiFi.setTxPower(WIFI_POWER_8_5dBm);

  server.on("/", handleRoot);
  server.on("/download", handleDownload);
  server.on("/clear", handleClear);
  server.begin();

  wifi_ap_active = true;
  ap_start_millis = millis();

  if (ok)
  {
    Serial.println("[LOGGER SUCCESS] Wi-Fi AP Started!");
    Serial.println("  >> SSID: SmartEC-Logger-AP");
    Serial.printf("  >> Password: '%s'\n", SECRET_LOGGER_AP_PASS);
    Serial.println("  >> IP: http://192.168.4.1");
    Serial.println("  >> TX Power: 8.5 dBm (Stabilized for SuperMini)");
  }
  else
  {
    Serial.println("[LOGGER ERROR] Failed to start SoftAP! Check hardware.");
  }
}

void stopWiFiAP()
{
  Serial.println("\n[LOGGER] Turning OFF Wi-Fi to save battery...");
  server.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  digitalWrite(LED_PIN, HIGH); // כיבוי לד חיווי
  wifi_ap_active = false;

  // החזרת תדר מעבד ל-80MHz לחיסכון מרבי בסוללה בזמן האזנה שקטה
  setCpuFrequencyMhz(80);
}

// ==============================================================================
// פקודות דיבאג דרך חיבור ה-USB של הלוגר למחשב
// ==============================================================================
void handleSerialCommands()
{
  if (Serial.available())
  {
    char c = Serial.read();
    if (c == 'd' || c == 'D')
    {
      flushRamBuffer();
      Serial.println("\n========== FULL LOG DUMP START ==========");
      File file = LittleFS.open(LOG_FILE_PATH, FILE_READ);
      if (file)
      {
        while (file.available())
        {
          Serial.write(file.read());
        }
        file.close();
      }
      else
      {
        Serial.println("(Log file empty or not found)");
      }
      Serial.println("\n========== FULL LOG DUMP END ==========\n");
    }
    else if (c == 'c' || c == 'C')
    {
      LittleFS.remove(LOG_FILE_PATH);
      current_session_text = "";
      session_count = 0;
      Serial.println("[LOGGER] Log file cleared successfully.");
    }
    else if (c == 's' || c == 'S')
    {
      flushRamBuffer();
      File file = LittleFS.open(LOG_FILE_PATH, FILE_READ);
      size_t sz = file ? file.size() : 0;
      if (file)
        file.close();
      Serial.printf("[LOGGER STATUS] Uptime: %s | Sessions: %lu | Log Size: %.1f KB | Wi-Fi: %s\n",
                    formatUptime().c_str(), session_count, (float)sz / 1024.0f,
                    wifi_ap_active ? "ON (192.168.4.1)" : "OFF");
    }
    else if (c == 'w' || c == 'W')
    {
      if (!wifi_ap_active)
        startWiFiAP();
      else
        stopWiFiAP();
    }
    else if (c == 'h' || c == 'H' || c == '?')
    {
      Serial.println("\n[LOGGER COMMANDS]:");
      Serial.println("  'd' - Dump full log to Serial");
      Serial.println("  'c' - Clear log file");
      Serial.println("  's' - Print logger status");
      Serial.println("  'w' - Toggle Wi-Fi Access Point on/off\n");
    }
  }
}

// ==============================================================================
// Setup & Loop
// ==============================================================================
void setup()
{
  // הורדת תדר מעבד ל-80MHz לצורך חיסכון מקסימלי בצריכת זרם מהסוללה (רק ~12mA)
  setCpuFrequencyMhz(80);

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH); // כיבוי לד (Active LOW)
  pinMode(AP_TOGGLE_BTN, INPUT_PULLUP);

  // USB CDC לחיבור למחשב
  Serial.begin(115200);

  // האזנה לקו ה-TX של בקר המונה:
  // הפעלת נגד PULLUP פנימי על פין ה-RX היא קריטית:
  // כאשר בקר המונה נכנס ל-Deep Sleep, פין ה-TX שלו צף (Floating). ה-Pullup מונע קליטת רעשים וג'יבריש!
  pinMode(SNIFFER_RX_PIN, INPUT_PULLUP);
  SnifferSerial.begin(115200, SERIAL_8N1, SNIFFER_RX_PIN, SNIFFER_TX_PIN);

  // כיבוי מוחלט של מודם ה-Wi-Fi כברירת מחדל כדי לאפשר עבודה רצופה של ימים על סוללה
  WiFi.mode(WIFI_OFF);

  if (!LittleFS.begin(true))
  {
    Serial.println("[LOGGER ERROR] LittleFS Mount Failed!");
  }
  else
  {
    Serial.println("[LOGGER] LittleFS Mounted successfully.");
  }

  Serial.println("\n========================================================");
  Serial.println("   SmartEC Passive Diagnostic Sniffer / Logger Ready   ");
  Serial.printf("   Listening on RX Pin: GPIO %d (Baud: 115200)\n", SNIFFER_RX_PIN);
  Serial.println("   Type 'h' for help | Press BOOT button to toggle Wi-Fi");
  Serial.println("========================================================\n");
}

void loop()
{
  // 1. קריאת תווי UART מבקר המונה ואגירתם בסשן הנוכחי
  while (SnifferSerial.available())
  {
    char c = SnifferSerial.read();
    uint32_t now = millis();

    if (!session_open)
    {
      session_open = true;
      current_session_text = "";
    }

    last_rx_char_time = now;
    if (current_session_text.length() < 16384) // הגנת גודל באפר ב-RAM
    {
      current_session_text += c;
    }

    // הדפסה חיה ל-USB Serial (אם מחובר מחשב ללוגר)
    Serial.write(c);
  }

  // 2. זיהוי סיום סשן התעוררות (שקט של 1.5 שניות מצד המונה)
  if (session_open && (millis() - last_rx_char_time > 1500))
  {
    session_open = false;

    // בדיקה חכמה: אם הסשן הוא רק רעש אתחול של ה-Bootloader מפולס רגיל (ללא נתוני אפליקציה) - מתעלמים לחלוטין!
    if (isUsefulLogSession(current_session_text))
    {
      session_count++;
      String clean_text = filterBootloaderNoise(current_session_text);

      String header = "\n\n========================================\n";
      header += "[WAKEUP SESSION #" + String(session_count) + " | Up: " + formatUptime() + "]\n";
      header += "========================================\n";

      appendLog(header + clean_text);
    }
    current_session_text = "";
  }

  // 3. טיפול בפקודות Serial מהמחשב
  handleSerialCommands();

  // 4. בדיקת לחיצה על כפתור BOOT (GPIO 9) להפעלת שרת Wi-Fi לצפייה בסלולר
  static uint32_t last_btn_check = 0;
  if (millis() - last_btn_check > 50)
  {
    last_btn_check = millis();
    if (digitalRead(AP_TOGGLE_BTN) == LOW)
    {
      delay(50); // Debounce
      if (digitalRead(AP_TOGGLE_BTN) == LOW)
      {
        if (!wifi_ap_active)
        {
          startWiFiAP();
        }
        else
        {
          stopWiFiAP();
        }
        // המתנה לשחרור הכפתור
        while (digitalRead(AP_TOGGLE_BTN) == LOW)
        {
          delay(10);
        }
      }
    }
  }

  // 5. ניהול שרת ה-Web אם ה-Wi-Fi דולק
  if (wifi_ap_active)
  {
    server.handleClient();

    // כיבוי אוטומטי של ה-WiFi אחרי 3 דקות ללא אינטראקציה כדי לשמור על חיי הסוללה
    if (millis() - ap_start_millis > AP_TIMEOUT_MS)
    {
      stopWiFiAP();
    }
  }

  delay(2); // מניעת הרעבת משימת ה-IDLE ב-FreeRTOS
}
