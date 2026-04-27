/**********************************************************************
 *  Smart Pet Food Dispenser — v2
 *  --------------------------------------------------------------------
 *  Platform : ESP32 Dev Kit (Arduino core for ESP32)
 *  Sensor   : HC-SR04 Ultrasonic  (Trig = GPIO 5, Echo = GPIO 18)
 *  Actuator : MG90S Servo Motor   (Signal = GPIO 13)
 *
 *  Required Arduino Libraries (Library Manager):
 *    - ESP32Servo            (Kevin Harrington / John K. Bennett)
 *    - Async TCP             (ESP32Async)
 *    - ESP Async WebServer   (ESP32Async)
 *    - ArduinoJson 7.x       (Benoit Blanchon)
 *
 *  Features:
 *    - Mobile-friendly dashboard with WebSocket live updates
 *    - Manual dispense + adjustable portion size (1-10 s) — persisted
 *    - Multiple scheduled feeds per day (NTP synced) — persisted
 *    - Daily feeding cap to prevent overfeeding
 *    - In-flash feeding history (last 50 dispenses)
 *    - mDNS hostname  ->  http://petfeeder.local/
 *    - Captive-portal WiFi setup (no hardcoded credentials needed)
 *    - ntfy.sh push notifications (low food, jam, dispense events)
 **********************************************************************/

#include <WiFi.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <time.h>

#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <ESP32Servo.h>
#include <ArduinoJson.h>

// =====================================================================
// Pins / hardware
// =====================================================================
constexpr uint8_t  PIN_TRIG  = 5;
constexpr uint8_t  PIN_ECHO  = 18;
constexpr uint8_t  PIN_SERVO = 13;

constexpr int      SERVO_OPEN_ANGLE   = 25;
constexpr int      SERVO_CLOSE_ANGLE  = 0;
constexpr int      SERVO_MIN_US       = 500;
constexpr int      SERVO_MAX_US       = 2500;
constexpr unsigned long PULSE_TIMEOUT_US = 30000;
constexpr unsigned long SAMPLE_INTERVAL_MS = 750;
constexpr unsigned long TELEMETRY_INTERVAL_MS = 5000;

// =====================================================================
// NTP / time
// =====================================================================
constexpr long  GMT_OFFSET_SEC      = 8 * 3600;   // PHT (UTC+8)
constexpr int   DST_OFFSET_SEC      = 0;
constexpr char  NTP_SERVER_1[]      = "pool.ntp.org";
constexpr char  NTP_SERVER_2[]      = "time.nist.gov";

// =====================================================================
// Captive-portal config
// =====================================================================
constexpr char  AP_SSID[]   = "PetFeeder-Setup";
constexpr char  AP_PASS[]   = "";          // open AP for first-run setup
constexpr char  DEFAULT_WIFI_SSID[] = "Shelby Company Limited";
constexpr char  DEFAULT_WIFI_PASS[] = "thomasshelby";
constexpr byte  DNS_PORT    = 53;
constexpr unsigned long WIFI_TIMEOUT_MS = 25000;

// =====================================================================
// Persistent config (stored in NVS)
// =====================================================================
constexpr uint8_t  MAX_SCHEDULES = 8;
constexpr size_t   HISTORY_SIZE  = 50;

struct Schedule {
  uint8_t  hour     = 0;        // 0-23
  uint8_t  minute   = 0;        // 0-59
  uint16_t durationDeci = 0;    // 0 = use default portion ; else x100ms
  bool     enabled  = false;
  uint8_t  portions = 1;        // multiplier of base portion (1-10)
  uint8_t  dayMask  = 0x7F;     // bit0=Sun ... bit6=Sat ; 0x7F = every day
  int16_t  lastFiredYday = -1;  // day-of-year of last firing (resets daily)
};

// History entry types:
//   0 = manual feed (button on dashboard)
//   1 = scheduled feed
//   2 = API feed
//   3 = web feed (websocket)
//   4 = LOW FOOD warning event
//   5 = JAM / cap-reached warning event
//  98 = periodic sensor telemetry snapshot
//  99 = cloud test heartbeat
struct LogEntry {
  uint32_t epoch        = 0;
  uint16_t durationDeci = 0;
  uint8_t  trigger      = 0;
};

struct Config {
  String   wifiSsid;
  String   wifiPass;
  uint16_t portionMs   = 2000;       // default 2.0 s
  uint8_t  dailyCap    = 10;         // max dispenses per day
  String   ntfyTopic;                // empty = disabled
  float    fullCm      = 5.0f;       // <= = High
  float    mediumCm    = 15.0f;      // <= = Medium ; > = Low/Empty
  String   supaUrl;                  // e.g. https://xxxxxxxx.supabase.co
  String   supaKey;                  // anon key
  String   deviceId;                 // identifier for this feeder in cloud DB
  Schedule schedules[MAX_SCHEDULES];
} cfg;

LogEntry  history[HISTORY_SIZE];
size_t    historyHead  = 0;          // index of next slot
size_t    historyCount = 0;          // how many entries valid (<= HISTORY_SIZE)
uint32_t  totalDispenses = 0;        // lifetime counter

Preferences prefs;

// =====================================================================
// Globals
// =====================================================================
AsyncWebServer    server(80);
AsyncWebSocket    ws("/ws");
DNSServer         dnsServer;
Servo             foodServo;

bool          inSetupMode      = false;     // true when running captive portal
bool          timeSynced       = false;
String        currentLevel     = "Unknown";
float         currentDistance  = -1.0f;
bool          dispensing       = false;
unsigned long dispenseStartMs  = 0;
unsigned long currentDispenseMs= 0;
unsigned long lastSampleMs     = 0;
unsigned long lastNotifyLowMs  = 0;
unsigned long lastTelemetryMs  = 0;
String        lastTrigger      = "manual";
uint32_t      todayCount       = 0;
int           cachedYday       = -1;        // for daily counter rollover

// =====================================================================
// Web UI (PROGMEM, served as text/html)
// =====================================================================
const char INDEX_HTML[] PROGMEM = R"HTML(
<!DOCTYPE html><html lang="en"><head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1.0,viewport-fit=cover">
<meta name="theme-color" content="#0f172a">
<link rel="manifest" href="/manifest.json">
<title>Smart Pet Feeder</title>
<style>
  *,*::before,*::after{box-sizing:border-box}
  html,body{margin:0;padding:0;min-height:100%}
  body{font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,Helvetica,Arial,sans-serif;
    background:linear-gradient(135deg,#0f172a 0%,#1e293b 50%,#334155 100%);
    color:#e2e8f0;min-height:100vh;padding:20px 14px 100px;
    -webkit-tap-highlight-color:transparent}
  .wrap{max-width:520px;margin:0 auto}
  header{text-align:center;margin-bottom:20px}
  header h1{margin:0 0 4px;font-size:1.7rem;font-weight:700;letter-spacing:-.02em;
    background:linear-gradient(90deg,#38bdf8,#a78bfa);
    -webkit-background-clip:text;background-clip:text;color:transparent}
  header p{margin:0;color:#94a3b8;font-size:.9rem}
  .card{background:rgba(15,23,42,.6);backdrop-filter:blur(14px);
    -webkit-backdrop-filter:blur(14px);
    border:1px solid rgba(148,163,184,.15);border-radius:18px;
    padding:18px;margin-bottom:14px;box-shadow:0 8px 24px rgba(0,0,0,.25)}
  .card h2{margin:0 0 12px;font-size:.78rem;letter-spacing:.18em;
    text-transform:uppercase;color:#94a3b8;font-weight:600}
  .ring{width:180px;height:180px;margin:6px auto 16px;border-radius:50%;
    display:flex;align-items:center;justify-content:center;position:relative;
    background:conic-gradient(var(--ring-color,#475569) var(--ring-pct,0%),rgba(148,163,184,.12) 0);
    transition:background .6s ease}
  .ring::before{content:"";position:absolute;inset:11px;background:#0b1220;border-radius:50%}
  .ring-inner{position:relative;text-align:center}
  .ring-label{font-size:.74rem;letter-spacing:.18em;text-transform:uppercase;color:#94a3b8}
  .ring-value{font-size:1.7rem;font-weight:700;margin-top:4px;color:#f1f5f9}
  .grid2{display:grid;grid-template-columns:1fr 1fr;gap:10px}
  .grid3{display:grid;grid-template-columns:1fr 1fr 1fr;gap:10px}
  .info{background:rgba(30,41,59,.5);border-radius:11px;padding:10px 12px;min-width:0}
  .info .k{font-size:.68rem;text-transform:uppercase;letter-spacing:.12em;color:#94a3b8}
  .info .v{font-size:1rem;font-weight:600;margin-top:3px;color:#f8fafc;
    overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
  .dot{display:inline-block;width:8px;height:8px;border-radius:50%;
    margin-right:6px;vertical-align:middle;background:#94a3b8}
  .dot.on{background:#22c55e;box-shadow:0 0 0 4px rgba(34,197,94,.18)}
  .dot.off{background:#ef4444}
  button.primary{width:100%;padding:16px 18px;border:none;border-radius:14px;
    background:linear-gradient(135deg,#2563eb,#7c3aed);color:#fff;
    font-size:1.05rem;font-weight:700;letter-spacing:.02em;cursor:pointer;
    box-shadow:0 10px 22px rgba(124,58,237,.35);
    transition:transform .1s ease,box-shadow .2s ease,opacity .2s ease}
  button.primary:hover{transform:translateY(-1px)}
  button.primary:active{transform:translateY(1px);box-shadow:0 5px 12px rgba(124,58,237,.3)}
  button.primary:disabled{opacity:.55;cursor:not-allowed;transform:none}
  button.ghost{background:rgba(30,41,59,.7);border:1px solid rgba(148,163,184,.18);
    color:#e2e8f0;border-radius:11px;padding:9px 12px;cursor:pointer;font-size:.85rem}
  button.ghost:hover{background:rgba(51,65,85,.7)}
  button.danger{background:rgba(127,29,29,.55);border:1px solid rgba(239,68,68,.4);color:#fecaca}
  input[type=range]{-webkit-appearance:none;appearance:none;width:100%;height:6px;
    background:linear-gradient(90deg,#3b82f6 var(--p,0%),rgba(71,85,105,.55) var(--p,0%));
    border-radius:999px;outline:none;cursor:pointer;margin:14px 0}
  input[type=range]::-webkit-slider-thumb{-webkit-appearance:none;appearance:none;
    width:22px;height:22px;background:#fff;border-radius:50%;border:3px solid #3b82f6;
    box-shadow:0 4px 12px rgba(59,130,246,.5);cursor:grab;transition:transform .15s ease}
  input[type=range]::-webkit-slider-thumb:active{cursor:grabbing;transform:scale(1.15)}
  input[type=range]::-moz-range-thumb{width:22px;height:22px;background:#fff;
    border-radius:50%;border:3px solid #3b82f6;box-shadow:0 4px 12px rgba(59,130,246,.5);
    cursor:grab}
  .portion-row{display:flex;justify-content:space-between;align-items:baseline;margin-top:10px}
  .portion-row .lbl{font-size:.74rem;text-transform:uppercase;letter-spacing:.12em;color:#94a3b8}
  .portion-row .val{font-size:1.45rem;font-weight:700;color:#f1f5f9;letter-spacing:-.01em}
  .portion-row .val small{font-size:.85rem;color:#94a3b8;font-weight:500;margin-left:3px}
  input[type=text],input[type=password],input[type=number],input[type=time],select{
    width:100%;background:rgba(30,41,59,.6);border:1px solid rgba(148,163,184,.2);
    border-radius:10px;padding:9px 11px;color:#f1f5f9;font-size:.92rem;
    font-family:inherit;outline:none}
  input:focus{border-color:#7c3aed}
  label{display:block;font-size:.72rem;text-transform:uppercase;letter-spacing:.12em;
    color:#94a3b8;margin:8px 0 4px}
  .row{display:flex;gap:8px;align-items:center}
  .row > *{flex:1;min-width:0}
  .pill{display:inline-block;padding:2px 9px;border-radius:999px;font-size:.7rem;
    background:rgba(124,58,237,.25);color:#c4b5fd;letter-spacing:.04em}
  .pill.warn{background:rgba(234,179,8,.18);color:#fde68a}
  .pill.bad{background:rgba(239,68,68,.18);color:#fecaca}
  .pill.ok{background:rgba(34,197,94,.18);color:#bbf7d0}
  .sched-item,.hist-item{display:flex;justify-content:space-between;align-items:center;
    padding:9px 11px;border-radius:10px;background:rgba(30,41,59,.45);
    margin-bottom:6px;font-size:.9rem}
  .sched-item .time{font-weight:700;font-size:1.05rem;color:#f1f5f9;letter-spacing:.02em}
  .sched-item .meta{font-size:.74rem;color:#94a3b8;margin-top:2px}
  .sched-actions{display:flex;gap:5px}
  .sched-actions button{padding:5px 9px;font-size:.75rem;border-radius:7px;border:none;
    background:rgba(51,65,85,.7);color:#e2e8f0;cursor:pointer}
  .sched-actions button.del{background:rgba(127,29,29,.5);color:#fecaca}
  .toast{position:fixed;left:50%;bottom:20px;transform:translateX(-50%) translateY(140%);
    background:#1e293b;color:#f1f5f9;padding:11px 17px;border-radius:11px;
    border:1px solid rgba(148,163,184,.2);box-shadow:0 10px 22px rgba(0,0,0,.35);
    transition:transform .3s ease;font-size:.92rem;max-width:90vw;text-align:center}
  .toast.show{transform:translateX(-50%) translateY(0)}
  details{margin-top:6px}
  summary{cursor:pointer;list-style:none;font-size:.78rem;letter-spacing:.18em;
    text-transform:uppercase;color:#94a3b8;font-weight:600;padding:4px 0}
  summary::-webkit-details-marker{display:none}
  summary:after{content:" v";float:right}
  details[open] summary:after{content:" ^"}
  .hist-list{max-height:240px;overflow-y:auto}
  footer{text-align:center;color:#64748b;font-size:.78rem;margin-top:14px}
  .switch{position:relative;display:inline-block;width:38px;height:22px}
  .switch input{opacity:0;width:0;height:0}
  .slider{position:absolute;cursor:pointer;inset:0;background:#475569;
    transition:.3s;border-radius:22px}
  .slider:before{position:absolute;content:"";height:16px;width:16px;left:3px;top:3px;
    background:#fff;transition:.3s;border-radius:50%}
  input:checked + .slider{background:#7c3aed}
  input:checked + .slider:before{transform:translateX(16px)}
  /* ---- Themed cards (Today's Schedule / Recent Activity) ---- */
  .card-head{display:flex;justify-content:space-between;align-items:center;margin-bottom:14px;gap:10px}
  .card-head h3{margin:0;font-size:1.12rem;font-weight:700;color:#f1f5f9;letter-spacing:-.01em}
  .round-btn{width:38px;height:38px;border-radius:50%;background:rgba(30,41,59,.7);
    border:1px solid rgba(148,163,184,.18);color:#e2e8f0;cursor:pointer;
    display:inline-flex;align-items:center;justify-content:center;font-size:1.35rem;
    font-weight:300;line-height:1;transition:background .2s ease,transform .1s ease}
  .round-btn:hover{background:rgba(51,65,85,.7);transform:scale(1.05)}
  .round-btn:active{transform:scale(.95)}
  .see-all{padding:7px 15px;border-radius:999px;background:rgba(30,41,59,.7);
    border:1px solid rgba(148,163,184,.18);color:#e2e8f0;font-size:.8rem;cursor:pointer;
    font-family:inherit}
  .see-all:hover{background:rgba(51,65,85,.7)}
  /* Schedule rows */
  .sched-row{position:relative;background:rgba(30,41,59,.45);border-radius:14px;
    padding:14px 14px 14px 18px;margin-bottom:10px;display:flex;
    justify-content:space-between;align-items:center;overflow:hidden;
    border:1px solid rgba(148,163,184,.08);transition:background .25s ease}
  .sched-row:last-child{margin-bottom:0}
  .sched-row.is-next{background:rgba(59,130,246,.07);
    border-color:rgba(59,130,246,.28)}
  .sched-row.is-next::before{content:"";position:absolute;left:0;top:10px;bottom:10px;
    width:3px;border-radius:3px;background:linear-gradient(180deg,#60a5fa,#7c3aed)}
  .sched-row.is-disabled{opacity:.5}
  .sched-l .s-date{font-size:.78rem;color:#60a5fa;font-weight:600;letter-spacing:.02em}
  .sched-l .s-time{font-size:1.45rem;font-weight:700;color:#f1f5f9;letter-spacing:-.01em;margin-top:1px}
  .sched-r{display:flex;flex-direction:column;align-items:flex-end;gap:8px}
  .sched-r .portions{font-size:.88rem;color:#cbd5e1}
  .sched-r-row{display:flex;align-items:center;gap:9px}
  .status-pill{padding:5px 12px;border-radius:999px;font-size:.74rem;font-weight:600}
  .status-done{background:rgba(71,85,105,.55);color:#cbd5e1}
  .status-next{background:linear-gradient(135deg,#3b82f6,#7c3aed);color:#fff;
    box-shadow:0 4px 10px rgba(59,130,246,.3)}
  .status-off{background:rgba(71,85,105,.35);color:#94a3b8}
  .sched-del{background:transparent;border:none;color:#64748b;cursor:pointer;
    font-size:1rem;padding:2px 7px;border-radius:6px;line-height:1;font-family:inherit}
  .sched-del:hover{color:#fecaca;background:rgba(127,29,29,.25)}
  /* Activity timeline */
  .act-row{display:flex;gap:14px;align-items:flex-start;position:relative;padding-bottom:18px}
  .act-row:last-child{padding-bottom:0}
  .act-rail{position:relative;flex:0 0 40px;height:40px}
  .act-icon{width:40px;height:40px;border-radius:50%;display:flex;
    align-items:center;justify-content:center;font-size:1rem;font-weight:700}
  .act-icon.act-blue{background:rgba(59,130,246,.22);color:#60a5fa}
  .act-icon.act-green{background:rgba(34,197,94,.22);color:#4ade80}
  .act-icon.act-yellow{background:rgba(234,179,8,.22);color:#fbbf24}
  .act-icon.act-red{background:rgba(239,68,68,.22);color:#fca5a5}
  .act-row:not(:last-child) .act-rail::after{content:"";position:absolute;
    top:44px;left:19px;width:2px;height:calc(100% + 14px - 44px);
    background:linear-gradient(180deg,rgba(148,163,184,.4),rgba(148,163,184,0))}
  .act-text{flex:1;min-width:0;padding-top:2px}
  .act-title{color:#f1f5f9;font-weight:600;font-size:.95rem;line-height:1.3}
  .act-meta{color:#94a3b8;font-size:.8rem;margin-top:3px}
  /* Add-Schedule dialog */
  dialog{background:#0f172a;color:#e2e8f0;border:1px solid rgba(148,163,184,.2);
    border-radius:20px;padding:22px;max-width:380px;width:90%;
    box-shadow:0 20px 50px rgba(0,0,0,.6)}
  dialog::backdrop{background:rgba(2,6,23,.7);backdrop-filter:blur(4px)}
  .dlg-head{display:flex;justify-content:space-between;align-items:center;margin-bottom:14px}
  .dlg-head h3{margin:0;font-size:1.35rem;font-weight:700;color:#f1f5f9;letter-spacing:-.01em}
  .dlg-x{width:34px;height:34px;font-size:1.1rem}
  dialog input[type=number],dialog input[type=time]{
    background:rgba(0,0,0,.35);border:1px solid rgba(148,163,184,.18);
    border-radius:14px;padding:14px 16px;font-size:1rem;font-weight:600;color:#f1f5f9}
  dialog label{font-size:.8rem;color:#94a3b8;text-transform:none;letter-spacing:0;
    margin:14px 0 6px;font-weight:500}
  .day-row{display:flex;gap:6px;margin-top:6px;flex-wrap:wrap}
  .day-chip{flex:1;min-width:34px;height:38px;padding:0;background:rgba(30,41,59,.55);
    border:1px solid rgba(148,163,184,.18);border-radius:10px;color:#cbd5e1;
    font-weight:600;font-size:.85rem;cursor:pointer;font-family:inherit;
    transition:all .15s ease}
  .day-chip:hover{background:rgba(51,65,85,.7)}
  .day-chip.on{background:linear-gradient(135deg,#3b82f6,#7c3aed);
    border-color:transparent;color:#fff;box-shadow:0 4px 10px rgba(59,130,246,.3)}
  .day-presets{display:flex;gap:6px;margin-top:10px;flex-wrap:wrap}
  .ghost-mini{background:rgba(30,41,59,.5);border:1px solid rgba(148,163,184,.15);
    color:#94a3b8;border-radius:999px;padding:5px 11px;font-size:.74rem;
    cursor:pointer;font-family:inherit}
  .ghost-mini:hover{background:rgba(51,65,85,.65);color:#e2e8f0}
  .save-btn{width:100%;margin-top:18px;padding:14px}
  .day-pill{display:inline-block;padding:2px 7px;border-radius:6px;
    background:rgba(59,130,246,.18);color:#93c5fd;font-size:.65rem;
    margin-right:3px;letter-spacing:.04em;font-weight:600}
  .day-pill.muted{background:rgba(71,85,105,.3);color:#64748b}
  .empty-msg{color:#64748b;font-size:.88rem;padding:18px 6px;text-align:center}
  /* Tabs */
  .tab{display:none;animation:fade .25s ease}
  .tab.active{display:block}
  @keyframes fade{from{opacity:0;transform:translateY(4px)}to{opacity:1;transform:none}}
  /* Bottom nav */
  .bot-nav{position:fixed;left:0;right:0;bottom:0;z-index:100;
    background:rgba(15,23,42,.92);backdrop-filter:blur(16px);-webkit-backdrop-filter:blur(16px);
    border-top:1px solid rgba(148,163,184,.12);
    display:flex;justify-content:space-around;padding:8px 4px calc(10px + env(safe-area-inset-bottom,0px))}
  .nav-btn{flex:1;background:transparent;border:none;color:#64748b;cursor:pointer;
    display:flex;flex-direction:column;align-items:center;gap:3px;padding:8px 4px;
    font-family:inherit;font-size:.7rem;font-weight:600;letter-spacing:.02em;
    transition:color .2s ease,transform .15s ease;border-radius:10px}
  .nav-btn:active{transform:scale(.94)}
  .nav-btn svg{width:22px;height:22px;stroke-width:2}
  .nav-btn.active{color:#3b82f6}
  .nav-btn.active svg{filter:drop-shadow(0 3px 8px rgba(59,130,246,.45))}
  /* Stats cards */
  .stat-grid{display:grid;grid-template-columns:1fr 1fr;gap:11px}
  .stat-card{background:rgba(30,41,59,.5);border:1px solid rgba(148,163,184,.08);
    border-radius:14px;padding:14px}
  .stat-card .ic{width:34px;height:34px;border-radius:10px;display:flex;
    align-items:center;justify-content:center;margin-bottom:9px}
  .ic.ic-blue{background:rgba(59,130,246,.18);color:#60a5fa}
  .ic.ic-green{background:rgba(34,197,94,.18);color:#4ade80}
  .ic.ic-yellow{background:rgba(234,179,8,.18);color:#fbbf24}
  .ic.ic-violet{background:rgba(167,139,250,.18);color:#c4b5fd}
  .stat-val{font-size:1.55rem;font-weight:700;color:#f1f5f9;line-height:1.05;letter-spacing:-.01em}
  .stat-lbl{font-size:.82rem;color:#94a3b8;margin-top:5px}
  /* Bar chart */
  .chart-wrap{margin-top:6px}
  .chart{display:flex;justify-content:space-between;align-items:flex-end;
    height:170px;gap:8px;padding:0 2px;border-bottom:1px solid rgba(148,163,184,.1)}
  .bar{flex:1;background:linear-gradient(180deg,#60a5fa,#3b82f6);
    border-radius:8px 8px 4px 4px;min-height:6px;position:relative;
    transition:height .5s ease}
  .bar.empty{background:rgba(71,85,105,.4)}
  .bar:hover::after{content:attr(data-v);position:absolute;top:-22px;left:50%;
    transform:translateX(-50%);background:#0f172a;color:#f1f5f9;
    padding:2px 7px;border-radius:6px;font-size:.7rem;white-space:nowrap;
    border:1px solid rgba(148,163,184,.2)}
  .chart-labels{display:flex;justify-content:space-between;margin-top:8px}
  .chart-labels span{flex:1;text-align:center;color:#94a3b8;font-size:.78rem;font-weight:500}
  @media (max-width:380px){.ring{width:160px;height:160px}.ring-value{font-size:1.5rem}
    header h1{font-size:1.5rem}.sched-l .s-time{font-size:1.25rem}
    .stat-val{font-size:1.3rem}}
</style>
</head><body>
<div class="wrap">
  <header><h1>Smart Pet Feeder</h1><p>Real-time food monitoring &amp; feeding</p></header>

  <!-- ====== HOME TAB ====== -->
  <div class="tab active" data-tab="home">
    <section class="card">
      <div class="ring" id="ring"><div class="ring-inner">
        <div class="ring-label">Food Level</div>
        <div class="ring-value" id="level">--</div>
      </div></div>
      <div class="grid2">
        <div class="info"><div class="k">Distance</div><div class="v" id="distance">-- cm</div></div>
        <div class="info"><div class="k">Connection</div>
          <div class="v"><span class="dot" id="dot"></span><span id="conn">Connecting</span></div></div>
      </div>
    </section>

    <section class="card">
      <h2>Quick Action</h2>
      <button class="primary" id="btn" onclick="dispense()">Dispense Food</button>
      <div class="portion-row">
        <span class="lbl">Portion Size</span>
        <span class="val"><span id="portionLbl">2.0</span><small>s</small></span>
      </div>
      <input type="range" id="portion" min="5" max="100" step="1" value="20"
        oninput="onPortionInput()" onchange="savePortion()">
    </section>

    <section class="card">
      <h2>Today</h2>
      <div class="grid3">
        <div class="info"><div class="k">Fed</div><div class="v"><span id="todayCount">0</span>/<span id="dailyCap">0</span></div></div>
        <div class="info"><div class="k">Last fed</div><div class="v" id="lastFed">--</div></div>
        <div class="info"><div class="k">Next</div><div class="v" id="nextFeed">--</div></div>
      </div>
    </section>
  </div>

  <!-- ====== SCHEDULE TAB ====== -->
  <div class="tab" data-tab="schedule">
    <section class="card">
      <div class="card-head">
        <h3>Today's Schedule</h3>
        <button class="round-btn" onclick="openSchedDialog()" aria-label="Add schedule">+</button>
      </div>
      <div id="schedList"></div>
    </section>

    <section class="card">
      <div class="card-head">
        <h3>Recent Activity</h3>
        <div class="row" style="max-width:190px">
          <button class="see-all" id="syncCloudBtn" onclick="syncCloudHistory()">Sync Cloud</button>
          <button class="see-all" id="seeAllBtn" onclick="toggleSeeAll()">See All</button>
        </div>
      </div>
      <div id="histList"></div>
    </section>
  </div>

  <!-- ====== STATS TAB ====== -->
  <div class="tab" data-tab="stats">
    <section class="card">
      <div class="card-head"><h3>Weekly Summary</h3></div>
      <div class="stat-grid">
        <div class="stat-card">
          <div class="ic ic-blue"><svg width="20" height="20" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M5 18c-1.5-2-1.5-5 0-7s4-3 6-2 3 3 2 5-3 4-5 4-2-0 0 2"/><circle cx="13" cy="7" r="2"/></svg></div>
          <div class="stat-val" id="statTotal">0</div>
          <div class="stat-lbl">Portions Dispensed</div>
        </div>
        <div class="stat-card">
          <div class="ic ic-green"><svg width="20" height="20" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><polyline points="3 17 9 11 13 15 21 7"/><polyline points="14 7 21 7 21 14"/></svg></div>
          <div class="stat-val" id="statAvg">0.0</div>
          <div class="stat-lbl">Avg Daily Portions</div>
        </div>
        <div class="stat-card">
          <div class="ic ic-yellow"><svg width="20" height="20" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><rect x="2" y="7" width="17" height="10" rx="2"/><line x1="22" y1="11" x2="22" y2="13"/><rect x="4" y="9" width="7" height="6" rx="1" fill="currentColor" stroke="none"/></svg></div>
          <div class="stat-val" id="statDays">--</div>
          <div class="stat-lbl">Estimated Food Left</div>
        </div>
        <div class="stat-card">
          <div class="ic ic-violet"><svg width="20" height="20" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M2 9c5.5-5 14.5-5 20 0"/><path d="M5 12.5c4-3.5 10-3.5 14 0"/><path d="M8.5 16c2-2 5-2 7 0"/><circle cx="12" cy="19.5" r="1.2" fill="currentColor"/></svg></div>
          <div class="stat-val" id="statUptime">--</div>
          <div class="stat-lbl">System Uptime</div>
        </div>
      </div>
    </section>

    <section class="card">
      <div class="card-head"><h3>Feeding Distribution</h3></div>
      <div class="chart-wrap">
        <div class="chart" id="chart">
          <div class="bar empty" style="height:6px"></div>
          <div class="bar empty" style="height:6px"></div>
          <div class="bar empty" style="height:6px"></div>
          <div class="bar empty" style="height:6px"></div>
          <div class="bar empty" style="height:6px"></div>
          <div class="bar empty" style="height:6px"></div>
          <div class="bar empty" style="height:6px"></div>
        </div>
        <div class="chart-labels">
          <span>Mon</span><span>Tue</span><span>Wed</span><span>Thu</span>
          <span>Fri</span><span>Sat</span><span>Sun</span>
        </div>
      </div>
    </section>
  </div>

  <!-- ====== SETTINGS TAB ====== -->
  <div class="tab" data-tab="settings">
    <section class="card">
      <div class="card-head"><h3>Feeder</h3></div>
      <label>Daily cap (max feeds / day)</label>
      <input type="number" id="cfgCap" min="1" max="50" value="10">
      <label>ntfy.sh topic <span style="text-transform:none;letter-spacing:0;color:#64748b">(empty to disable push alerts)</span></label>
      <input type="text" id="cfgNtfy" placeholder="petfeeder-yourname-secret">
      <label>Sensor calibration</label>
      <div class="row">
        <div><span style="font-size:.7rem;color:#94a3b8">Full &le; (cm)</span>
          <input type="number" id="cfgFull" step="0.5" min="0" max="200" value="5"></div>
        <div><span style="font-size:.7rem;color:#94a3b8">Medium &le; (cm)</span>
          <input type="number" id="cfgMed" step="0.5" min="0" max="200" value="15"></div>
      </div>
      <button class="primary" style="margin-top:14px" onclick="saveSettings()">Save Settings</button>
    </section>

    <section class="card">
      <div class="card-head">
        <h3>Cloud (Supabase)</h3>
        <span id="supaStatus" class="status-pill status-off">Not Configured</span>
      </div>
      <p style="color:#94a3b8;font-size:.84rem;margin:0 0 10px;line-height:1.45">
        Mirror every feed and warning event to your own Supabase project. Run the
        <code style="color:#cbd5e1;background:rgba(30,41,59,.7);padding:1px 6px;border-radius:6px;font-size:.78rem">events</code>
        SQL schema first, then paste your project URL and anon key below.
      </p>
      <label>Project URL</label>
      <input type="text" id="cfgSupaUrl" placeholder="https://xxxxxxxxxxxx.supabase.co">
      <label>Anon Key
        <span id="supaKeyHint" style="text-transform:none;letter-spacing:0;color:#64748b"></span>
      </label>
      <input type="password" id="cfgSupaKey" placeholder="eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9...">
      <label>Device ID <span style="text-transform:none;letter-spacing:0;color:#64748b">(used as device_id column)</span></label>
      <input type="text" id="cfgDeviceId" placeholder="petfeeder-livingroom">
      <div class="row" style="margin-top:14px">
        <button class="primary" onclick="saveSettings()">Save Cloud Config</button>
        <button class="ghost" onclick="testSupa()" id="supaTestBtn">Test Connection</button>
      </div>
    </section>

    <section class="card">
      <div class="card-head"><h3>Device</h3></div>
      <div class="row">
        <button class="ghost danger" onclick="resetWiFi()">Reset WiFi</button>
        <button class="ghost" onclick="reboot()">Reboot</button>
      </div>
    </section>
  </div>

  <dialog id="schedDialog">
    <div class="dlg-head">
      <h3>Add New Schedule</h3>
      <button type="button" class="round-btn dlg-x" onclick="closeSchedDialog()" aria-label="Close">&times;</button>
    </div>
    <form method="dialog" id="schedForm" onsubmit="return submitSched(event)">
      <label>Time</label>
      <input type="time" id="newSchedTime" required>
      <label>Portions (1-10)</label>
      <input type="number" id="newPortions" min="1" max="10" step="1" value="1" required>
      <label>Repeat</label>
      <div class="day-row" id="dayRow">
        <button type="button" class="day-chip" data-bit="1">S</button>
        <button type="button" class="day-chip" data-bit="2">M</button>
        <button type="button" class="day-chip" data-bit="4">T</button>
        <button type="button" class="day-chip" data-bit="8">W</button>
        <button type="button" class="day-chip" data-bit="16">T</button>
        <button type="button" class="day-chip" data-bit="32">F</button>
        <button type="button" class="day-chip" data-bit="64">S</button>
      </div>
      <div class="day-presets">
        <button type="button" class="ghost-mini" onclick="setDays(127)">Every day</button>
        <button type="button" class="ghost-mini" onclick="setDays(62)">Weekdays</button>
        <button type="button" class="ghost-mini" onclick="setDays(65)">Weekends</button>
      </div>
      <button type="submit" class="primary save-btn">Save Schedule</button>
    </form>
  </dialog>

  <footer><span id="hostname"></span> · <span id="ts">--</span></footer>
</div>

<nav class="bot-nav">
  <button class="nav-btn active" data-tab="home" onclick="switchTab('home')">
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-linecap="round" stroke-linejoin="round"><path d="M3 11l9-8 9 8"/><path d="M5 10v10h14V10"/><path d="M10 20v-6h4v6"/></svg>
    <span>Home</span>
  </button>
  <button class="nav-btn" data-tab="schedule" onclick="switchTab('schedule')">
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-linecap="round" stroke-linejoin="round"><rect x="3" y="5" width="18" height="16" rx="2"/><line x1="3" y1="9" x2="21" y2="9"/><line x1="8" y1="3" x2="8" y2="7"/><line x1="16" y1="3" x2="16" y2="7"/></svg>
    <span>Schedule</span>
  </button>
  <button class="nav-btn" data-tab="stats" onclick="switchTab('stats')">
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-linecap="round" stroke-linejoin="round"><line x1="6" y1="20" x2="6" y2="13"/><line x1="12" y1="20" x2="12" y2="8"/><line x1="18" y1="20" x2="18" y2="15"/></svg>
    <span>Stats</span>
  </button>
  <button class="nav-btn" data-tab="settings" onclick="switchTab('settings')">
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="3"/><path d="M19.4 15a1.65 1.65 0 0 0 .33 1.82l.06.06a2 2 0 0 1-2.83 2.83l-.06-.06a1.65 1.65 0 0 0-1.82-.33 1.65 1.65 0 0 0-1 1.51V21a2 2 0 0 1-4 0v-.09a1.65 1.65 0 0 0-1-1.51 1.65 1.65 0 0 0-1.82.33l-.06.06a2 2 0 0 1-2.83-2.83l.06-.06a1.65 1.65 0 0 0 .33-1.82 1.65 1.65 0 0 0-1.51-1H3a2 2 0 0 1 0-4h.09a1.65 1.65 0 0 0 1.51-1 1.65 1.65 0 0 0-.33-1.82l-.06-.06a2 2 0 0 1 2.83-2.83l.06.06a1.65 1.65 0 0 0 1.82.33h0a1.65 1.65 0 0 0 1-1.51V3a2 2 0 0 1 4 0v.09a1.65 1.65 0 0 0 1 1.51h0a1.65 1.65 0 0 0 1.82-.33l.06-.06a2 2 0 0 1 2.83 2.83l-.06.06a1.65 1.65 0 0 0-.33 1.82v0a1.65 1.65 0 0 0 1.51 1H21a2 2 0 0 1 0 4h-.09a1.65 1.65 0 0 0-1.51 1z"/></svg>
    <span>Settings</span>
  </button>
</nav>

<div id="toast" class="toast"></div>

<script>
let ws,reconnectT,state={};
const connect = ()=>{
  try{
    const proto=location.protocol==='https:'?'wss':'ws';
    ws=new WebSocket(proto+'://'+location.host+'/ws');
    ws.onopen=()=>{setConn(true); ws.send('status')};
    ws.onclose=()=>{setConn(false);clearTimeout(reconnectT);reconnectT=setTimeout(connect,1500)};
    ws.onerror=()=>{try{ws.close()}catch(e){}};
    ws.onmessage=(ev)=>{try{const d=JSON.parse(ev.data);applyState(d)}catch(e){console.warn(e)}};
  }catch(e){
    setConn(false);
    console.warn('WebSocket init failed, using polling fallback', e);
  }
}
const setConn = (ok)=>{
  document.getElementById('dot').className='dot '+(ok?'on':'off');
  document.getElementById('conn').textContent=ok?'Online':'Offline';
}
const activeTabName = ()=>{
  const t=document.querySelector('.tab.active');
  return t ? t.dataset.tab : '';
}
const isEditingSettings = ()=>{
  if(activeTabName()!=='settings') return false;
  const ae=document.activeElement;
  return !!(ae && ae.id && ae.id.startsWith('cfg'));
}
window.addEventListener('error', (e)=>{
  try{ showToast('UI error: '+(e.message||'unknown')); }catch(_){}
  console.warn('UI error', e);
});
const pollState = ()=>{
  fetch('/api/state',{cache:'no-store'})
    .then(r=>r.json())
    .then(d=>{
      applyState(d);
      // Show live even if websocket is unavailable
      if(!ws || ws.readyState!==1) setConn(true);
    })
    .catch(()=>{
      if(!ws || ws.readyState!==1) setConn(false);
    });
}
const applyState = (d)=>{
  state=Object.assign(state,d);
  if(d.level!==undefined)setLevel(d.level);
  if(d.distance!==undefined)
    document.getElementById('distance').textContent=(d.distance<0?'--':d.distance.toFixed(1))+' cm';
  if(d.dispensing!==undefined)setDispensing(d.dispensing);
  if(d.portionMs!==undefined && Date.now() > _portionLock){
    document.getElementById('portion').value=Math.round(d.portionMs/100);
    document.getElementById('portionLbl').textContent=(d.portionMs/1000).toFixed(1);
    paintPortion();
  }
  if(d.dailyCap!==undefined)document.getElementById('dailyCap').textContent=d.dailyCap;
  if(d.todayCount!==undefined)document.getElementById('todayCount').textContent=d.todayCount;
  if(d.lastFed!==undefined)document.getElementById('lastFed').textContent=d.lastFed||'--';
  if(d.nextFeed!==undefined)document.getElementById('nextFeed').textContent=d.nextFeed||'--';
  if(d.host!==undefined)document.getElementById('hostname').textContent=d.host;
  if(d.schedules!==undefined)renderSchedules(d.schedules);
  if(d.history!==undefined)renderHistory(d.history);
  if(activeTabName()==='stats') renderStats();
  if(d.cfg!==undefined){
    document.getElementById('cfgCap').value=d.cfg.dailyCap||10;
    // Avoid clobbering user input while actively editing settings fields.
    if(!isEditingSettings()){
      document.getElementById('cfgNtfy').value=d.cfg.ntfyTopic||'';
      document.getElementById('cfgFull').value=d.cfg.fullCm||5;
      document.getElementById('cfgMed').value=d.cfg.mediumCm||15;
      document.getElementById('cfgSupaUrl').value=d.cfg.supaUrl||'';
      document.getElementById('cfgDeviceId').value=d.cfg.deviceId||'';
    }
    const st=document.getElementById('supaStatus');
    const hint=document.getElementById('supaKeyHint');
    if(d.cfg.supaSet){
      st.textContent='Connected'; st.className='status-pill status-next';
      hint.textContent=' (saved, ends with •••'+(d.cfg.supaKeyTail||'')+'  — paste new key to replace)';
      document.getElementById('cfgSupaKey').placeholder='Leave blank to keep saved key';
    } else {
      st.textContent='Not Configured'; st.className='status-pill status-off';
      hint.textContent='';
      document.getElementById('cfgSupaKey').placeholder='eyJhbGciOi...';
    }
  }
  document.getElementById('ts').textContent=new Date().toLocaleTimeString();
}
const setLevel = (level)=>{
  document.getElementById('level').textContent=level;
  const ring=document.getElementById('ring');
  let pct=0,color='#475569';
  if(level==='High'){pct=100;color='#22c55e'}
  else if(level==='Medium'){pct=60;color='#eab308'}
  else if(level==='Low/Empty'){pct=20;color='#ef4444'}
  ring.style.setProperty('--ring-pct',pct+'%');
  ring.style.setProperty('--ring-color',color);
}
const setDispensing = (on)=>{
  const b=document.getElementById('btn');
  b.disabled=on;b.textContent=on?'Dispensing...':'Dispense Food';
  if(on)showToast('Dispensing food');
}
const showToast = (msg)=>{
  const t=document.getElementById('toast');t.textContent=msg;t.classList.add('show');
  clearTimeout(t._h);t._h=setTimeout(()=>t.classList.remove('show'),2200);
}
const dispense = ()=>{
  if(ws&&ws.readyState===1)ws.send('dispense');
  else fetch('/api/dispense',{method:'POST'});
}
let _portionLock=0;
const paintPortion = ()=>{
  const r=document.getElementById('portion');
  const pct=((r.value-r.min)/(r.max-r.min))*100;
  r.style.setProperty('--p',pct+'%');
}
const onPortionInput = ()=>{
  _portionLock = Date.now() + 4000;
  const v=document.getElementById('portion').value;
  document.getElementById('portionLbl').textContent=(v/10).toFixed(1);
  paintPortion();
}
const savePortion = ()=>{
  _portionLock = Date.now() + 4000;
  const v=document.getElementById('portion').value;
  fetch('/api/portion',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({portionMs:v*100})}).then(()=>{
      _portionLock = Date.now() + 1500;
      showToast('Portion saved');
    });
}
const switchTab = (name)=>{
  document.querySelectorAll('.tab').forEach(t=>{
    t.classList.toggle('active', t.dataset.tab===name);
  });
  document.querySelectorAll('.nav-btn').forEach(b=>{
    b.classList.toggle('active', b.dataset.tab===name);
  });
  if(name==='stats') renderStats();
  window.scrollTo({top:0,behavior:'smooth'});
}
const fmtUptime = (ms)=>{
  if(!ms||ms<0) return '--';
  const s=Math.floor(ms/1000);
  const d=Math.floor(s/86400);
  const h=Math.floor((s%86400)/3600);
  const m=Math.floor((s%3600)/60);
  if(d>=1) return d+'d '+h+'h';
  if(h>=1) return h+'h '+m+'m';
  return m+'m';
}
const renderStats = ()=>{
  const list = state.history || [];
  const now = Date.now();
  const cutoff = now - 7*86400000;
  const buckets = [0,0,0,0,0,0,0]; // Sun..Sat (JS Date.getDay)
  let total7 = 0;
  list.forEach(h=>{
    if(!h.epoch) return;
    if(h.trigger>3) return; // skip warning events
    const t = h.epoch*1000;
    if(t < cutoff) return;
    const wd = new Date(t).getDay();
    buckets[wd]++;
    total7++;
  });
  const avg = (total7/7);
  document.getElementById('statTotal').textContent = total7;
  document.getElementById('statAvg').textContent = avg.toFixed(1);
  // Estimated days left
  let daysLeft = '--';
  const dist = state.distance;
  if(typeof dist==='number' && dist>=0){
    // Treat 25cm as ~empty, 0cm as full; ~50 portions when full
    const fullness = Math.max(0, Math.min(1, 1 - dist/25));
    const portionsLeft = fullness * 50;
    if(avg > 0.05) daysLeft = Math.max(0, Math.round(portionsLeft / avg)) + ' Days';
    else daysLeft = Math.round(fullness*100) + '%';
  }
  document.getElementById('statDays').textContent = daysLeft;
  document.getElementById('statUptime').textContent = fmtUptime(state.uptimeMs);
  // Bar chart Mon..Sun ordering
  const order = [1,2,3,4,5,6,0]; // Mon, Tue, ..., Sun
  const max = Math.max(1, ...buckets);
  const bars = document.querySelectorAll('#chart .bar');
  order.forEach((wd,i)=>{
    const v = buckets[wd];
    const pct = v ? (v/max)*100 : 0;
    const h = v ? Math.max(8, pct*1.6) : 6;
    if(bars[i]){
      bars[i].style.height = h + 'px';
      bars[i].dataset.v = v + (v===1?' feed':' feeds');
      bars[i].classList.toggle('empty', v===0);
    }
  });
}
const fmt12h = (h,m)=>{
  const pad=n=>String(n).padStart(2,'0');
  const ap=h>=12?'PM':'AM';
  let hh=h%12; if(hh===0)hh=12;
  return pad(hh)+':'+pad(m)+' '+ap;
}
const todayDateLabel = ()=>{
  return new Date().toLocaleDateString(undefined,{month:'short',day:'2-digit'});
}
const nowMinutes = ()=>{const d=new Date();return d.getHours()*60+d.getMinutes();}
const DAY_LBL=['Sun','Mon','Tue','Wed','Thu','Fri','Sat'];
const dayMaskLabel = (m)=>{
  m = m||0x7F;
  if(m===0x7F) return 'Daily';
  if(m===62)   return 'Weekdays';
  if(m===65)   return 'Weekends';
  let out='';
  for(let i=0;i<7;i++) if(m&(1<<i)) out += '<span class="day-pill">'+DAY_LBL[i].slice(0,1)+'</span>';
  return out;
}
const dayMaskFiresToday = (m)=>{
  return ((m||0x7F)>>(new Date().getDay()))&1;
}
const renderSchedules = (list)=>{
  const c=document.getElementById('schedList'); c.innerHTML='';
  if(!list||!list.length){
    c.innerHTML='<div class="empty-msg">No schedules yet. Tap + to add one.</div>';
    return;
  }
  const sorted=list.slice().sort((a,b)=>(a.hour-b.hour)||(a.minute-b.minute));
  const cur=nowMinutes();
  let nextIdx=-1;
  sorted.forEach((s,i)=>{
    if(nextIdx>=0)return;
    if(!s.enabled||s.firedToday)return;
    if(!dayMaskFiresToday(s.dayMask))return;
    if(s.hour*60+s.minute>=cur)nextIdx=i;
  });
  if(nextIdx<0){
    sorted.forEach((s,i)=>{
      if(nextIdx>=0)return;
      if(s.enabled&&!s.firedToday&&dayMaskFiresToday(s.dayMask))nextIdx=i;
    });
  }
  const today=todayDateLabel();
  sorted.forEach((s,i)=>{
    const isNext=(i===nextIdx);
    const firesToday=dayMaskFiresToday(s.dayMask);
    const isDone=!!s.firedToday;
    const cls=['sched-row'];
    if(isNext)cls.push('is-next');
    if(!s.enabled||!firesToday)cls.push('is-disabled');
    let pill='';
    if(isDone)pill='<span class="status-pill status-done">Done</span>';
    else if(isNext)pill='<span class="status-pill status-next">Next</span>';
    else if(!s.enabled)pill='<span class="status-pill status-off">Off</span>';
    else if(!firesToday)pill='<span class="status-pill status-off">Skip</span>';
    const p=s.portions||1;
    const dm=s.dayMask||0x7F;
    const dayInfo = (dm===0x7F)?'':'<div style="margin-top:4px">'+dayMaskLabel(dm)+'</div>';
    const row=document.createElement('div');
    row.className=cls.join(' ');
    row.innerHTML=
      '<div class="sched-l">'+
        '<div class="s-date">'+today+'</div>'+
        '<div class="s-time">'+fmt12h(s.hour,s.minute)+'</div>'+
        dayInfo+
      '</div>'+
      '<div class="sched-r">'+
        '<div class="sched-r-row">'+
          '<span class="portions">'+p+' '+(p===1?'Portion':'Portions')+'</span>'+
          pill+
        '</div>'+
        '<div class="sched-r-row">'+
          '<label class="switch" style="margin:0"><input type="checkbox" '+
          (s.enabled?'checked':'')+' onchange="toggleSched('+s.id+',this.checked)">'+
          '<span class="slider"></span></label>'+
          '<button class="sched-del" onclick="delSchedule('+s.id+')" aria-label="Delete">&times;</button>'+
        '</div>'+
      '</div>';
    c.appendChild(row);
  });
}
let _seeAll=false;
const toggleSeeAll = ()=>{
  _seeAll=!_seeAll;
  document.getElementById('seeAllBtn').textContent=_seeAll?'Show Less':'See All';
  if(state.history)renderHistory(state.history);
}
const relTime = (epoch)=>{
  if(!epoch)return '--';
  const d=new Date(epoch*1000);
  const now=new Date();
  const sameDay=d.toDateString()===now.toDateString();
  const yest=new Date(now); yest.setDate(now.getDate()-1);
  const isYest=d.toDateString()===yest.toDateString();
  const time=d.toLocaleTimeString(undefined,{hour:'2-digit',minute:'2-digit'});
  if(sameDay)return 'Today, '+time;
  if(isYest)return 'Yesterday, '+time;
  return d.toLocaleDateString(undefined,{month:'short',day:'2-digit'})+', '+time;
}
const ACT_DEFS={
  0:['act-blue','&#9757;', h=>'Manual Feed Successful'+(h.durationDeci?' ('+(h.durationDeci/10).toFixed(1)+'s)':'')],
  1:['act-green','&#10003;', h=>'Scheduled Feed ('+(h.durationDeci/10).toFixed(1)+'s)'],
  2:['act-blue','&#8644;', h=>'API Feed ('+(h.durationDeci/10).toFixed(1)+'s)'],
  3:['act-blue','&#9757;', h=>'Web Feed ('+(h.durationDeci/10).toFixed(1)+'s)'],
  4:['act-yellow','!', h=>'Low Food Warning'],
  5:['act-red','!', h=>'Daily Cap Reached']
};
const renderHistory = (list)=>{
  const c=document.getElementById('histList'); c.innerHTML='';
  if(!list||!list.length){
    c.innerHTML='<div class="empty-msg">No activity yet.</div>';
    return;
  }
  const reversed=list.slice().reverse();
  const items=_seeAll?reversed:reversed.slice(0,4);
  items.forEach(h=>{
    const def=ACT_DEFS[h.trigger]||ACT_DEFS[0];
    const row=document.createElement('div');
    row.className='act-row';
    row.innerHTML=
      '<div class="act-rail"><div class="act-icon '+def[0]+'">'+def[1]+'</div></div>'+
      '<div class="act-text">'+
        '<div class="act-title">'+def[2](h)+'</div>'+
        '<div class="act-meta">'+relTime(h.epoch)+'</div>'+
      '</div>';
    c.appendChild(row);
  });
}
const setDays = (mask)=>{
  document.querySelectorAll('#dayRow .day-chip').forEach(b=>{
    const bit=parseInt(b.dataset.bit);
    b.classList.toggle('on', (mask & bit)!==0);
  });
}
const getDays = ()=>{
  let m=0;
  document.querySelectorAll('#dayRow .day-chip.on').forEach(b=>{ m |= parseInt(b.dataset.bit); });
  return m;
}
const bindDayChips = ()=>{
  document.querySelectorAll('#dayRow .day-chip').forEach(b=>{
    b.onclick=()=>b.classList.toggle('on');
  });
}
const openSchedDialog = ()=>{
  const dlg=document.getElementById('schedDialog');
  document.getElementById('newSchedTime').value='';
  document.getElementById('newPortions').value=1;
  setDays(0x7F);
  if(dlg.showModal)dlg.showModal();else dlg.setAttribute('open','');
}
const closeSchedDialog = ()=>{
  const dlg=document.getElementById('schedDialog');
  if(dlg.close)dlg.close();else dlg.removeAttribute('open');
}
const submitSched = (ev)=>{
  ev.preventDefault();
  const v=document.getElementById('newSchedTime').value;
  if(!v)return false;
  const [h,m]=v.split(':').map(Number);
  let portions=parseInt(document.getElementById('newPortions').value)||1;
  portions = Math.max(1, Math.min(10, portions));
  let dayMask=getDays();
  if(!dayMask){showToast('Pick at least one day');return false}
  fetch('/api/schedule',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({hour:h,minute:m,enabled:true,portions:portions,dayMask:dayMask})})
    .then(r=>r.json()).then(j=>{
      if(j.error){showToast('Error: '+j.error);return}
      showToast('Schedule added');
      closeSchedDialog();
    });
  return false;
}
const toggleSched = (id,on)=>{
  fetch('/api/schedule/'+id,{method:'PATCH',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({enabled:on})});
}
const delSchedule = (id)=>{
  if(!confirm('Delete this schedule?'))return;
  fetch('/api/schedule/'+id,{method:'DELETE'}).then(()=>showToast('Schedule removed'));
}
const saveSettings = ()=>{
  const body={
    dailyCap:parseInt(document.getElementById('cfgCap').value)||10,
    ntfyTopic:document.getElementById('cfgNtfy').value.trim(),
    fullCm:parseFloat(document.getElementById('cfgFull').value)||5,
    mediumCm:parseFloat(document.getElementById('cfgMed').value)||15,
    supaUrl:document.getElementById('cfgSupaUrl').value.trim(),
    deviceId:document.getElementById('cfgDeviceId').value.trim(),
  };
  const k=document.getElementById('cfgSupaKey').value.trim();
  if(k) body.supaKey = k;
  fetch('/api/settings',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify(body)}).then(()=>{
      showToast('Settings saved');
      document.getElementById('cfgSupaKey').value='';
    });
}
const testSupa = ()=>{
  const btn=document.getElementById('supaTestBtn');
  btn.disabled=true; const old=btn.textContent; btn.textContent='Testing...';
  fetch('/api/supa-test',{method:'POST'})
    .then(r=>r.json()).then(j=>{
      if(j.ok) showToast('Cloud OK ('+j.code+') as '+j.device);
      else showToast('Cloud failed (code '+j.code+')');
    }).catch(()=>showToast('Test request failed'))
    .finally(()=>{ btn.disabled=false; btn.textContent=old; });
}
const syncCloudHistory = ()=>{
  const btn=document.getElementById('syncCloudBtn');
  if(!btn) return;
  btn.disabled=true;
  const old=btn.textContent;
  btn.textContent='Syncing...';
  fetch('/api/cloud-history?limit=50')
    .then(r=>r.json())
    .then(rows=>{
      if(!Array.isArray(rows)){ showToast('Cloud history unavailable'); return; }
      const mapped=rows.map(e=>{
        let ts = Date.parse(e.created_at||'');
        if(Number.isNaN(ts)) ts = Date.now();
        const durMs = parseInt(e.duration_ms||0);
        return {
          epoch: Math.floor(ts/1000),
          durationDeci: Math.max(0, Math.round(durMs/100)),
          trigger: parseInt(e.type||0)
        };
      });
      state.history = mapped;
      renderHistory(mapped);
      showToast('Cloud history synced ('+mapped.length+')');
    })
    .catch(()=>showToast('Cloud sync failed'))
    .finally(()=>{ btn.disabled=false; btn.textContent=old; });
}
const resetWiFi = ()=>{
  if(!confirm('Forget WiFi credentials and restart? You will need to reconnect via the setup portal.'))return;
  fetch('/api/reset-wifi',{method:'POST'}).then(()=>showToast('Restarting...'));
}
const reboot = ()=>{
  if(!confirm('Reboot the device?'))return;
  fetch('/api/reboot',{method:'POST'}).then(()=>showToast('Rebooting...'));
}
connect();
bindDayChips();
paintPortion();
pollState();
setInterval(pollState, 3000);
setInterval(()=>{ if(state.schedules)renderSchedules(state.schedules); },60000);
setInterval(()=>{
  if(state.uptimeMs!==undefined) state.uptimeMs += 30000;
  if(activeTabName()==='stats') renderStats();
},30000);
</script>
</body></html>
)HTML";

// =====================================================================
// Captive-portal HTML (minimal)
// =====================================================================
const char SETUP_HTML[] PROGMEM = R"HTML(
<!DOCTYPE html><html lang="en"><head><meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1.0">
<title>Pet Feeder Setup</title>
<style>
  body{font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif;
    background:linear-gradient(135deg,#0f172a,#334155);color:#e2e8f0;
    margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;padding:20px}
  .card{background:rgba(15,23,42,.7);border:1px solid rgba(148,163,184,.15);
    border-radius:18px;padding:26px;max-width:380px;width:100%;
    box-shadow:0 10px 30px rgba(0,0,0,.4)}
  h1{margin:0 0 6px;font-size:1.45rem;background:linear-gradient(90deg,#38bdf8,#a78bfa);
    -webkit-background-clip:text;background-clip:text;color:transparent}
  p{color:#94a3b8;font-size:.9rem;margin-top:0}
  label{display:block;font-size:.75rem;letter-spacing:.1em;text-transform:uppercase;
    color:#94a3b8;margin:14px 0 5px}
  input,select{width:100%;background:rgba(30,41,59,.6);border:1px solid rgba(148,163,184,.2);
    border-radius:10px;padding:11px 12px;color:#f1f5f9;font-size:1rem;
    font-family:inherit;outline:none;box-sizing:border-box}
  button{width:100%;padding:14px;border:none;border-radius:12px;margin-top:18px;
    background:linear-gradient(135deg,#2563eb,#7c3aed);color:#fff;font-size:1.05rem;
    font-weight:700;cursor:pointer}
</style></head><body>
<form class="card" method="POST" action="/setup">
  <h1>Pet Feeder Setup</h1>
  <p>Connect your feeder to your home WiFi. After saving, the device will reboot and join your network.</p>
  <label>WiFi SSID <span style="text-transform:none;letter-spacing:0;color:#64748b">(type or pick)</span></label>
  <input name="ssid" id="ssid" list="networks" autocomplete="off" required placeholder="MyWiFi">
  <datalist id="networks">__OPTIONS__</datalist>
  <label>WiFi Password</label>
  <input name="pass" type="password" placeholder="(leave empty for open networks)">
  <button type="submit">Save &amp; Connect</button>
  <a href="/?rescan=1" style="display:block;text-align:center;margin-top:14px;color:#94a3b8;font-size:.85rem">Rescan networks</a>
</form></body></html>
)HTML";

// =====================================================================
// Forward declarations
// =====================================================================
String stateJson(bool full = false);
String schedulesJson();
String historyJson();
void   broadcastState(bool full = false);
void   notifyClients();
void   saveConfig();
void   loadConfig();
void   saveHistory();
void   loadHistory();
void   updateLevel();
void   publishTelemetry();
void   updateDispenseState();
void   pollSchedules();
void   sendNtfy(const String& title, const String& message, const String& priority = "default");
String supaDeviceId();
String supaBaseUrl();
bool   supaFetchHistoryJson(uint8_t limit, String& outJson);
void   supaPollCommands();
void   supaPostEvent(uint8_t type, uint32_t durationMs);
int    supaTestPost();
void   startDispense(uint32_t durationMs, uint8_t trigger);
void   buildAndStartPortal();
void   buildAndStartMainServer();
void   nameFromMac(char* out, size_t n);

// =====================================================================
// Sensor & level helpers
// =====================================================================
float measureDistanceCm() {
  digitalWrite(PIN_TRIG, LOW);
  delayMicroseconds(3);
  digitalWrite(PIN_TRIG, HIGH);
  delayMicroseconds(10);
  digitalWrite(PIN_TRIG, LOW);
  unsigned long us = pulseIn(PIN_ECHO, HIGH, PULSE_TIMEOUT_US);
  if (us == 0) return -1.0f;
  return (us * 0.0343f) * 0.5f;
}

String classifyLevel(float cm) {
  if (cm < 0)            return "Unknown";
  if (cm <= cfg.fullCm)  return "High";
  if (cm <= cfg.mediumCm) return "Medium";
  return "Low/Empty";
}

// =====================================================================
// NVS load / save
// =====================================================================
void loadConfig() {
  prefs.begin("petfeeder", true);
  cfg.wifiSsid  = prefs.getString("ssid", "");
  cfg.wifiPass  = prefs.getString("pass", "");
  cfg.portionMs = prefs.getUShort("portion", 2000);
  cfg.dailyCap  = prefs.getUChar("cap", 10);
  cfg.ntfyTopic = prefs.getString("ntfy", "");
  cfg.fullCm    = prefs.getFloat("fullCm", 5.0f);
  cfg.mediumCm  = prefs.getFloat("medCm", 15.0f);
  cfg.supaUrl   = prefs.getString("supaUrl", "");
  cfg.supaKey   = prefs.getString("supaKey", "");
  cfg.deviceId  = prefs.getString("devId", "");
  size_t sLen = prefs.getBytesLength("sched");
  if (sLen == sizeof(cfg.schedules)) {
    prefs.getBytes("sched", cfg.schedules, sLen);
  }
  totalDispenses = prefs.getULong("total", 0);
  prefs.end();
}

void saveConfig() {
  prefs.begin("petfeeder", false);
  prefs.putString("ssid",   cfg.wifiSsid);
  prefs.putString("pass",   cfg.wifiPass);
  prefs.putUShort("portion", cfg.portionMs);
  prefs.putUChar("cap",     cfg.dailyCap);
  prefs.putString("ntfy",   cfg.ntfyTopic);
  prefs.putFloat("fullCm",  cfg.fullCm);
  prefs.putFloat("medCm",   cfg.mediumCm);
  prefs.putString("supaUrl", cfg.supaUrl);
  prefs.putString("supaKey", cfg.supaKey);
  prefs.putString("devId",   cfg.deviceId);
  prefs.putBytes("sched",   cfg.schedules, sizeof(cfg.schedules));
  prefs.putULong("total",   totalDispenses);
  prefs.end();
}

void loadHistory() {
  prefs.begin("petfeeder", true);
  size_t hLen = prefs.getBytesLength("hist");
  if (hLen == sizeof(history)) {
    prefs.getBytes("hist", history, hLen);
  }
  historyHead  = prefs.getUShort("hHead", 0);
  historyCount = prefs.getUShort("hCount", 0);
  prefs.end();
  if (historyHead  >= HISTORY_SIZE) historyHead  = 0;
  if (historyCount >  HISTORY_SIZE) historyCount = HISTORY_SIZE;
}

void saveHistory() {
  prefs.begin("petfeeder", false);
  prefs.putBytes("hist",   history, sizeof(history));
  prefs.putUShort("hHead", (uint16_t)historyHead);
  prefs.putUShort("hCount",(uint16_t)historyCount);
  prefs.end();
}

void appendHistory(uint16_t durationDeci, uint8_t trigger) {
  LogEntry e;
  e.epoch         = (uint32_t)time(nullptr);
  e.durationDeci  = durationDeci;
  e.trigger       = trigger;
  history[historyHead] = e;
  historyHead = (historyHead + 1) % HISTORY_SIZE;
  if (historyCount < HISTORY_SIZE) historyCount++;
  if (trigger <= 3) {
    totalDispenses++;
    prefs.begin("petfeeder", false);
    prefs.putULong("total", totalDispenses);
    prefs.end();
  }
  saveHistory();
  supaPostEvent(trigger, (uint32_t)durationDeci * 100);
}

// Log a non-feed event (warning / alert)
void appendEvent(uint8_t eventType) {
  appendHistory(0, eventType);
  broadcastState(true);
}

// =====================================================================
// Daily counter / next feed helpers
// =====================================================================
void updateTodayCounter() {
  time_t now = time(nullptr);
  if (now < 1700000000) return;     // not synced yet
  struct tm tinfo;
  localtime_r(&now, &tinfo);
  int yday = tinfo.tm_yday;
  if (yday != cachedYday) {
    cachedYday = yday;
    todayCount = 0;
    time_t midnightToday = now - tinfo.tm_hour*3600 - tinfo.tm_min*60 - tinfo.tm_sec;
    for (size_t i = 0; i < historyCount; i++) {
      if (history[i].epoch >= (uint32_t)midnightToday && history[i].trigger <= 3) todayCount++;
    }
  }
}

String describeTimestamp(uint32_t epoch) {
  if (!epoch) return "--";
  time_t t = epoch;
  struct tm tinfo;
  localtime_r(&t, &tinfo);
  char buf[24];
  strftime(buf, sizeof(buf), "%H:%M", &tinfo);
  return String(buf);
}

String describeNextFeed() {
  if (!timeSynced) return "--";
  time_t now = time(nullptr);
  struct tm tinfo;
  localtime_r(&now, &tinfo);
  int curMins = tinfo.tm_hour * 60 + tinfo.tm_min;
  int bestDelta = INT32_MAX;
  int bestH = -1, bestM = -1;
  for (auto& s : cfg.schedules) {
    if (!s.enabled) continue;
    int sm = s.hour * 60 + s.minute;
    int delta = sm - curMins;
    if (delta <= 0) delta += 24 * 60;
    if (delta < bestDelta) { bestDelta = delta; bestH = s.hour; bestM = s.minute; }
  }
  if (bestH < 0) return "--";
  char buf[10];
  snprintf(buf, sizeof(buf), "%02d:%02d", bestH, bestM);
  return String(buf);
}

String describeLastFed() {
  if (historyCount == 0) return "--";
  size_t lastIdx = (historyHead + HISTORY_SIZE - 1) % HISTORY_SIZE;
  return describeTimestamp(history[lastIdx].epoch);
}

// =====================================================================
// State JSON serialisation
// =====================================================================
String stateJson(bool full) {
  JsonDocument doc;
  doc["level"]      = currentLevel;
  doc["distance"]   = (currentDistance < 0) ? -1 : (int)(currentDistance * 10) / 10.0;
  doc["dispensing"] = dispensing;
  doc["portionMs"]  = cfg.portionMs;
  doc["dailyCap"]   = cfg.dailyCap;
  doc["todayCount"] = todayCount;
  doc["lastFed"]    = describeLastFed();
  doc["nextFeed"]   = describeNextFeed();
  doc["host"]       = WiFi.getHostname() ? WiFi.getHostname() : "petfeeder";
  doc["uptimeMs"]   = (uint32_t)millis();

  if (full) {
    int todayYday = -1;
    {
      time_t nowt = time(nullptr);
      if (nowt > 100000) {
        struct tm tinfo;
        if (localtime_r(&nowt, &tinfo)) todayYday = tinfo.tm_yday;
      }
    }
    JsonArray sa = doc["schedules"].to<JsonArray>();
    for (uint8_t i = 0; i < MAX_SCHEDULES; i++) {
      auto& s = cfg.schedules[i];
      if (!s.enabled && s.hour == 0 && s.minute == 0 && s.lastFiredYday == -1) continue;
      JsonObject o = sa.add<JsonObject>();
      o["id"] = i;
      o["hour"] = s.hour;
      o["minute"] = s.minute;
      o["enabled"] = s.enabled;
      o["durationDeci"] = s.durationDeci;
      o["portions"] = s.portions;
      o["dayMask"]  = s.dayMask ? s.dayMask : 0x7F;
      o["firedToday"] = (todayYday >= 0 && s.lastFiredYday == todayYday);
    }
    doc["nowEpoch"] = (uint32_t)time(nullptr);
    JsonArray ha = doc["history"].to<JsonArray>();
    for (size_t i = 0; i < historyCount; i++) {
      size_t idx = (historyHead + HISTORY_SIZE - historyCount + i) % HISTORY_SIZE;
      JsonObject o = ha.add<JsonObject>();
      o["epoch"]        = history[idx].epoch;
      o["durationDeci"] = history[idx].durationDeci;
      o["trigger"]      = history[idx].trigger;
    }
    JsonObject c = doc["cfg"].to<JsonObject>();
    c["dailyCap"]  = cfg.dailyCap;
    c["ntfyTopic"] = cfg.ntfyTopic;
    c["fullCm"]    = cfg.fullCm;
    c["mediumCm"]  = cfg.mediumCm;
    c["supaUrl"]   = cfg.supaUrl;
    c["deviceId"]  = supaDeviceId();
    c["supaSet"]   = cfg.supaKey.length() >= 20;
    if (cfg.supaKey.length() >= 4) {
      c["supaKeyTail"] = cfg.supaKey.substring(cfg.supaKey.length() - 4);
    } else {
      c["supaKeyTail"] = "";
    }
  }
  String out;
  serializeJson(doc, out);
  return out;
}

void broadcastState(bool full) {
  if (ws.count() == 0) return;
  ws.textAll(stateJson(full));
}

// =====================================================================
// ntfy.sh push
// =====================================================================
void sendNtfy(const String& title, const String& message, const String& priority) {
  if (cfg.ntfyTopic.isEmpty() || WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = "https://ntfy.sh/" + cfg.ntfyTopic;
  if (!http.begin(client, url)) return;
  http.addHeader("Title", title);
  http.addHeader("Priority", priority);
  http.addHeader("Tags", "dog,bell");
  int code = http.POST(message);
  Serial.printf("[NTFY] %s -> %d\n", url.c_str(), code);
  http.end();
}

// =====================================================================
// Supabase event posting (REST API over HTTPS)
// =====================================================================
String supaDeviceId() {
  if (cfg.deviceId.length()) return cfg.deviceId;
  const char* hn = WiFi.getHostname();
  return String(hn ? hn : "petfeeder");
}

String supaBaseUrl() {
  String base = cfg.supaUrl;
  if (base.endsWith("/")) base.remove(base.length() - 1);
  if (base.endsWith("/rest/v1")) base.remove(base.length() - 8);
  if (base.endsWith("/rest/v1/")) base.remove(base.length() - 9);
  return base;
}

void supaPostEvent(uint8_t type, uint32_t durationMs) {
  if (cfg.supaUrl.length() < 10 || cfg.supaKey.length() < 20) return;
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  String base = supaBaseUrl();
  String url = base + "/rest/v1/events";
  if (!http.begin(client, url)) { Serial.println(F("[SUPA] begin failed")); return; }
  http.setTimeout(8000);
  http.addHeader("apikey", cfg.supaKey);
  http.addHeader("Authorization", String("Bearer ") + cfg.supaKey);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Prefer", "return=minimal");

  JsonDocument doc;
  doc["device_id"]   = supaDeviceId();
  doc["type"]        = type;
  doc["duration_ms"] = (int32_t)durationMs;
  uint8_t portions = 1;
  if (durationMs > 0 && cfg.portionMs > 0) {
    uint16_t p = (uint16_t)(durationMs / cfg.portionMs);
    portions = p > 0 ? p : 1;
  }
  doc["portions"]    = portions;
  if (currentDistance >= 0) doc["distance_cm"] = currentDistance;
  if (currentLevel.length()) doc["level"] = currentLevel;
  String body; serializeJson(doc, body);

  int code = http.POST(body);
  if (code >= 200 && code < 300) Serial.printf("[SUPA] event type=%u OK (%d)\n", type, code);
  else Serial.printf("[SUPA] event type=%u FAIL (%d) %s\n", type, code, http.errorToString(code).c_str());
  http.end();
}

// Sends a heartbeat-style test event; returns the HTTP code (or negative on error)
int supaTestPost() {
  if (cfg.supaUrl.length() < 10 || cfg.supaKey.length() < 20) return -100;
  if (WiFi.status() != WL_CONNECTED) return -101;
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  String base = supaBaseUrl();
  String url = base + "/rest/v1/events";
  if (!http.begin(client, url)) return -102;
  http.setTimeout(8000);
  http.addHeader("apikey", cfg.supaKey);
  http.addHeader("Authorization", String("Bearer ") + cfg.supaKey);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Prefer", "return=minimal");

  JsonDocument doc;
  doc["device_id"]   = supaDeviceId();
  doc["type"]        = 99; // 99 = test heartbeat
  doc["duration_ms"] = 0;
  doc["portions"]    = 0;
  if (currentDistance >= 0) doc["distance_cm"] = currentDistance;
  if (currentLevel.length()) doc["level"] = currentLevel;
  String body; serializeJson(doc, body);

  int code = http.POST(body);
  Serial.printf("[SUPA] test code=%d\n", code);
  http.end();
  return code;
}

bool supaFetchHistoryJson(uint8_t limit, String& outJson) {
  outJson = "[]";
  if (cfg.supaUrl.length() < 10 || cfg.supaKey.length() < 20) return false;
  if (WiFi.status() != WL_CONNECTED) return false;
  if (limit == 0) limit = 30;
  if (limit > 100) limit = 100;

  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  String dev = supaDeviceId();
  dev.replace(" ", "%20");
  String url = supaBaseUrl() + "/rest/v1/events?select=created_at,type,duration_ms,portions,level,distance_cm"
             + "&device_id=eq." + dev + "&order=created_at.desc&limit=" + String(limit);
  if (!http.begin(client, url)) return false;
  http.setTimeout(9000);
  http.addHeader("apikey", cfg.supaKey);
  http.addHeader("Authorization", String("Bearer ") + cfg.supaKey);
  http.addHeader("Accept", "application/json");
  int code = http.GET();
  if (code >= 200 && code < 300) {
    outJson = http.getString();
    http.end();
    return true;
  }
  Serial.printf("[SUPA] cloud-history FAIL (%d)\n", code);
  http.end();
  return false;
}

void supaPollCommands() {
  static unsigned long lastPollMs = 0;
  if (millis() - lastPollMs < 7000) return;
  lastPollMs = millis();
  if (cfg.supaUrl.length() < 10 || cfg.supaKey.length() < 20) return;
  if (WiFi.status() != WL_CONNECTED) return;

  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  String dev = supaDeviceId();
  dev.replace(" ", "%20");
  String url = supaBaseUrl() + "/rest/v1/commands?select=id,action,payload"
             + "&device_id=eq." + dev + "&status=eq.pending&order=created_at.asc&limit=1";
  if (!http.begin(client, url)) return;
  http.setTimeout(8000);
  http.addHeader("apikey", cfg.supaKey);
  http.addHeader("Authorization", String("Bearer ") + cfg.supaKey);
  http.addHeader("Accept", "application/json");
  int code = http.GET();
  if (code < 200 || code >= 300) { http.end(); return; }
  String body = http.getString();
  http.end();

  JsonDocument arrDoc;
  if (deserializeJson(arrDoc, body) != DeserializationError::Ok || !arrDoc.is<JsonArray>()) return;
  JsonArray arr = arrDoc.as<JsonArray>();
  if (arr.size() == 0) return;

  JsonObject cmd = arr[0].as<JsonObject>();
  int id = cmd["id"] | 0;
  String action = cmd["action"] | "";
  bool ok = false;
  String result = "ignored";
  if (action == "dispense") {
    int portions = 1;
    if (cmd["payload"].is<JsonObject>()) {
      portions = cmd["payload"]["portions"] | 1;
    }
    portions = constrain(portions, 1, 10);
    startDispense((uint32_t)cfg.portionMs * portions, 2);
    ok = true;
    result = String("dispensed ") + portions + " portion(s)";
  } else if (action == "reboot") {
    ok = true;
    result = "rebooting";
  } else {
    result = "unknown action";
  }

  HTTPClient patch;
  String patchUrl = supaBaseUrl() + "/rest/v1/commands?id=eq." + String(id);
  if (patch.begin(client, patchUrl)) {
    patch.setTimeout(8000);
    patch.addHeader("apikey", cfg.supaKey);
    patch.addHeader("Authorization", String("Bearer ") + cfg.supaKey);
    patch.addHeader("Content-Type", "application/json");
    patch.addHeader("Prefer", "return=minimal");
    JsonDocument p;
    p["status"] = ok ? "done" : "failed";
    p["result"] = result;
    String pb; serializeJson(p, pb);
    patch.PATCH(pb);
    patch.end();
  }

  Serial.printf("[SUPA] cmd id=%d action=%s => %s\n", id, action.c_str(), result.c_str());
  if (action == "reboot" && ok) {
    delay(300);
    ESP.restart();
  }
}

// =====================================================================
// Dispense state machine
// =====================================================================
void writeServoAngle(int angle) {
  angle = constrain(angle, SERVO_CLOSE_ANGLE, SERVO_OPEN_ANGLE);
  int pulseUs = map(angle, 0, 180, SERVO_MIN_US, SERVO_MAX_US);
  foodServo.writeMicroseconds(pulseUs);
}

void startDispense(uint32_t durationMs, uint8_t trigger) {
  if (dispensing) return;
  if (todayCount >= cfg.dailyCap) {
    Serial.println(F("[DISPENSE] Refused: daily cap reached"));
    sendNtfy("Daily cap reached", "Refused dispense — daily limit hit.", "low");
    appendEvent(5);
    return;
  }
  if (durationMs == 0) durationMs = cfg.portionMs;
  if (durationMs < 200)  durationMs = 200;
  if (durationMs > 10000) durationMs = 10000;
  dispensing       = true;
  dispenseStartMs  = millis();
  currentDispenseMs= durationMs;
  writeServoAngle(SERVO_OPEN_ANGLE);
  Serial.printf("[DISPENSE] OPEN  trigger=%u  ms=%u\n", trigger, durationMs);
  appendHistory((uint16_t)(durationMs / 100), trigger);
  todayCount++;
  broadcastState(true);
  const char* trgStr = (trigger == 1) ? "scheduled" : (trigger == 2) ? "API" : (trigger == 3) ? "web" : "manual";
  sendNtfy("Feeding pet", String("Dispensed (") + trgStr + ", " + String(durationMs / 1000.0, 1) + " s)", "default");
}

void updateDispenseState() {
  if (dispensing && (millis() - dispenseStartMs >= currentDispenseMs)) {
    writeServoAngle(SERVO_CLOSE_ANGLE);
    dispensing = false;
    Serial.println(F("[DISPENSE] CLOSE"));
    broadcastState(false);
  }
}

// =====================================================================
// Schedule polling
// =====================================================================
void pollSchedules() {
  if (!timeSynced) return;
  static unsigned long lastCheck = 0;
  if (millis() - lastCheck < 5000) return;
  lastCheck = millis();
  time_t now = time(nullptr);
  struct tm tinfo;
  localtime_r(&now, &tinfo);
  uint8_t mask = (uint8_t)(1 << (tinfo.tm_wday & 7));
  for (auto& s : cfg.schedules) {
    if (!s.enabled) continue;
    uint8_t dm = s.dayMask ? s.dayMask : 0x7F;
    if (!(dm & mask)) continue;
    if (s.hour == tinfo.tm_hour && s.minute == tinfo.tm_min &&
        s.lastFiredYday != tinfo.tm_yday) {
      s.lastFiredYday = tinfo.tm_yday;
      saveConfig();
      Serial.printf("[SCHED] Firing %02d:%02d (%u portions)\n", s.hour, s.minute, s.portions);
      uint32_t base = s.durationDeci > 0 ? (uint32_t)s.durationDeci * 100 : (uint32_t)cfg.portionMs;
      uint8_t  p    = s.portions > 0 ? s.portions : 1;
      startDispense(base * p, 1);
    }
  }
}


// =====================================================================
// Periodic level sampling
// =====================================================================
void updateLevel() {
  if (millis() - lastSampleMs < SAMPLE_INTERVAL_MS) return;
  lastSampleMs = millis();

  float d = measureDistanceCm();
  String lv = classifyLevel(d);
  bool changed = (lv != currentLevel) ||
                 (d >= 0 && fabs(d - currentDistance) >= 0.5f) ||
                 (d < 0 && currentDistance >= 0);
  bool wentLow = (lv == "Low/Empty" && currentLevel != "Low/Empty");
  currentDistance = d;
  currentLevel    = lv;
  if (changed) broadcastState(false);
  if (wentLow && (millis() - lastNotifyLowMs > 60UL * 60UL * 1000UL)) {
    lastNotifyLowMs = millis();
    sendNtfy("Food low", "Pet feeder is running low on food.", "high");
    appendEvent(4);
  }
}

void publishTelemetry() {
  if (millis() - lastTelemetryMs < TELEMETRY_INTERVAL_MS) return;
  lastTelemetryMs = millis();
  if (WiFi.status() != WL_CONNECTED) return;
  // 98 marks periodic sensor telemetry snapshots in Supabase events.
  supaPostEvent(98, 0);
}

// =====================================================================
// WebSocket events
// =====================================================================
void onWsEvent(AsyncWebSocket *server, AsyncWebSocketClient *client,
               AwsEventType type, void *arg, uint8_t *data, size_t len) {
  switch (type) {
    case WS_EVT_CONNECT:
      Serial.printf("[WS] #%u connected\n", client->id());
      client->text(stateJson(true));
      break;
    case WS_EVT_DISCONNECT:
      Serial.printf("[WS] #%u disconnected\n", client->id());
      break;
    case WS_EVT_DATA: {
      AwsFrameInfo *info = (AwsFrameInfo*)arg;
      if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) {
        String msg;
        msg.reserve(len + 1);
        for (size_t i = 0; i < len; ++i) msg += (char)data[i];
        msg.trim();
        if (msg == "dispense")     startDispense(0, 3);
        else if (msg == "status")  client->text(stateJson(true));
      }
      break;
    }
    default: break;
  }
}

// =====================================================================
// Helper to derive a unique hostname from MAC
// =====================================================================
void nameFromMac(char* out, size_t n) {
  uint8_t mac[6];
  WiFi.macAddress(mac);
  snprintf(out, n, "petfeeder-%02x%02x", mac[4], mac[5]);
}

// =====================================================================
// Main web server (post-WiFi)
// =====================================================================
void buildAndStartMainServer() {
  ws.onEvent(onWsEvent);
  server.addHandler(&ws);

  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) {
    AsyncWebServerResponse* r = req->beginResponse(200, "text/html; charset=utf-8", INDEX_HTML);
    r->addHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    r->addHeader("Pragma", "no-cache");
    r->addHeader("Expires", "0");
    req->send(r);
  });

  server.on("/manifest.json", HTTP_GET, [](AsyncWebServerRequest *req) {
    static const char* MAN = "{\"name\":\"Smart Pet Feeder\",\"short_name\":\"PetFeeder\","
      "\"start_url\":\"/\",\"display\":\"standalone\",\"background_color\":\"#0f172a\","
      "\"theme_color\":\"#0f172a\",\"icons\":[]}";
    AsyncWebServerResponse* r = req->beginResponse(200, "application/manifest+json", MAN);
    r->addHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    req->send(r);
  });

  server.on("/api/state", HTTP_GET, [](AsyncWebServerRequest *req) {
    req->send(200, "application/json", stateJson(true));
  });

  server.on("/api/dispense", HTTP_POST, [](AsyncWebServerRequest *req) {
    startDispense(0, 2);
    req->send(200, "application/json", stateJson(false));
  });

  AsyncCallbackJsonWebHandler* portionH = new AsyncCallbackJsonWebHandler(
    "/api/portion", [](AsyncWebServerRequest *req, JsonVariant &json) {
      uint32_t ms = json["portionMs"] | 0;
      if (ms < 200) ms = 200;
      if (ms > 10000) ms = 10000;
      cfg.portionMs = (uint16_t)ms;
      saveConfig();
      broadcastState(true);
      req->send(200, "application/json", "{\"ok\":true}");
    });
  server.addHandler(portionH);

  AsyncCallbackJsonWebHandler* settingsH = new AsyncCallbackJsonWebHandler(
    "/api/settings", [](AsyncWebServerRequest *req, JsonVariant &json) {
      if (json["dailyCap"].is<int>())     cfg.dailyCap  = (uint8_t)constrain((int)json["dailyCap"], 1, 50);
      if (json["ntfyTopic"].is<const char*>()) cfg.ntfyTopic = String((const char*)json["ntfyTopic"]);
      if (json["fullCm"].is<float>())     cfg.fullCm    = (float)json["fullCm"];
      if (json["mediumCm"].is<float>())   cfg.mediumCm  = (float)json["mediumCm"];
      if (json["supaUrl"].is<const char*>())  cfg.supaUrl  = String((const char*)json["supaUrl"]);
      if (json["supaKey"].is<const char*>())  cfg.supaKey  = String((const char*)json["supaKey"]);
      if (json["deviceId"].is<const char*>()) cfg.deviceId = String((const char*)json["deviceId"]);
      saveConfig();
      broadcastState(true);
      req->send(200, "application/json", "{\"ok\":true}");
    });
  server.addHandler(settingsH);

  AsyncCallbackJsonWebHandler* schedAdd = new AsyncCallbackJsonWebHandler(
    "/api/schedule", [](AsyncWebServerRequest *req, JsonVariant &json) {
      int hour     = json["hour"]   | -1;
      int minute   = json["minute"] | -1;
      bool en      = json["enabled"] | true;
      int dur      = json["durationDeci"] | 0;
      int portions = json["portions"] | 1;
      int dayMask  = json["dayMask"] | 0x7F;
      if (hour < 0 || hour > 23 || minute < 0 || minute > 59) {
        req->send(400, "application/json", "{\"error\":\"bad time\"}"); return;
      }
      portions = constrain(portions, 1, 10);
      dayMask  = constrain(dayMask, 1, 0x7F);
      int slot = -1;
      for (int i = 0; i < MAX_SCHEDULES; i++) {
        if (!cfg.schedules[i].enabled &&
            cfg.schedules[i].hour == 0 && cfg.schedules[i].minute == 0) { slot = i; break; }
      }
      if (slot < 0) { req->send(409, "application/json", "{\"error\":\"full\"}"); return; }
      cfg.schedules[slot].hour          = (uint8_t)hour;
      cfg.schedules[slot].minute        = (uint8_t)minute;
      cfg.schedules[slot].enabled       = en;
      cfg.schedules[slot].durationDeci  = (uint16_t)dur;
      cfg.schedules[slot].portions      = (uint8_t)portions;
      cfg.schedules[slot].dayMask       = (uint8_t)dayMask;
      cfg.schedules[slot].lastFiredYday = -1;
      saveConfig();
      broadcastState(true);
      req->send(200, "application/json", "{\"ok\":true}");
    });
  server.addHandler(schedAdd);

  AsyncCallbackJsonWebHandler* schedPatch = new AsyncCallbackJsonWebHandler(
    "/api/schedule/*", [](AsyncWebServerRequest *req, JsonVariant &json) {
      String url = req->url();
      int idx = url.substring(url.lastIndexOf('/') + 1).toInt();
      if (idx < 0 || idx >= MAX_SCHEDULES) { req->send(404, "application/json", "{\"error\":\"nope\"}"); return; }
      if (json["enabled"].is<bool>())              cfg.schedules[idx].enabled       = json["enabled"];
      if (json["hour"].is<int>())                  cfg.schedules[idx].hour          = (uint8_t)constrain((int)json["hour"], 0, 23);
      if (json["minute"].is<int>())                cfg.schedules[idx].minute        = (uint8_t)constrain((int)json["minute"], 0, 59);
      if (json["durationDeci"].is<int>())          cfg.schedules[idx].durationDeci  = (uint16_t)json["durationDeci"];
      if (json["portions"].is<int>())              cfg.schedules[idx].portions      = (uint8_t)constrain((int)json["portions"], 1, 10);
      if (json["dayMask"].is<int>())               cfg.schedules[idx].dayMask       = (uint8_t)constrain((int)json["dayMask"], 1, 0x7F);
      cfg.schedules[idx].lastFiredYday = -1;
      saveConfig();
      broadcastState(true);
      req->send(200, "application/json", "{\"ok\":true}");
    });
  server.addHandler(schedPatch);

  server.on("/api/schedule/*", HTTP_DELETE, [](AsyncWebServerRequest *req) {
    String url = req->url();
    int idx = url.substring(url.lastIndexOf('/') + 1).toInt();
    if (idx < 0 || idx >= MAX_SCHEDULES) { req->send(404, "application/json", "{\"error\":\"nope\"}"); return; }
    cfg.schedules[idx] = Schedule();
    saveConfig();
    broadcastState(true);
    req->send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/reset-wifi", HTTP_POST, [](AsyncWebServerRequest *req) {
    cfg.wifiSsid = "";
    cfg.wifiPass = "";
    saveConfig();
    req->send(200, "application/json", "{\"ok\":true}");
    delay(300);
    ESP.restart();
  });

  server.on("/api/reboot", HTTP_POST, [](AsyncWebServerRequest *req) {
    req->send(200, "application/json", "{\"ok\":true}");
    delay(300);
    ESP.restart();
  });

  server.on("/api/supa-test", HTTP_POST, [](AsyncWebServerRequest *req) {
    int code = supaTestPost();
    JsonDocument d;
    d["code"]   = code;
    d["ok"]     = (code >= 200 && code < 300);
    d["device"] = supaDeviceId();
    String out; serializeJson(d, out);
    req->send(200, "application/json", out);
  });

  server.on("/api/cloud-history", HTTP_GET, [](AsyncWebServerRequest *req) {
    uint8_t lim = 30;
    if (req->hasParam("limit")) {
      lim = (uint8_t)constrain(req->getParam("limit")->value().toInt(), 1, 100);
    }
    String raw;
    if (!supaFetchHistoryJson(lim, raw)) {
      req->send(500, "application/json", "{\"ok\":false,\"error\":\"cloud fetch failed\"}");
      return;
    }
    req->send(200, "application/json", raw);
  });

  server.onNotFound([](AsyncWebServerRequest *req) {
    req->send(404, "text/plain", "Not found");
  });

  server.begin();
}

// =====================================================================
// Captive-portal server
// =====================================================================
String scanNetworksOptions() {
  int n = WiFi.scanNetworks(false, true);
  String out;
  for (int i = 0; i < n && i < 30; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;
    s.replace("\"", "&quot;");
    out += "<option value=\"" + s + "\">" + String(WiFi.RSSI(i)) + " dBm</option>";
  }
  WiFi.scanDelete();
  return out;
}

void buildAndStartPortal() {
  inSetupMode = true;
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, strlen(AP_PASS) ? AP_PASS : nullptr);
  IPAddress ip = WiFi.softAPIP();
  Serial.printf("[PORTAL] AP \"%s\" IP=%s\n", AP_SSID, ip.toString().c_str());
  dnsServer.start(DNS_PORT, "*", ip);

  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) {
    String html(FPSTR(SETUP_HTML));
    html.replace("__OPTIONS__", scanNetworksOptions());
    req->send(200, "text/html; charset=utf-8", html);
  });

  server.on("/setup", HTTP_POST, [](AsyncWebServerRequest *req) {
    if (req->hasParam("ssid", true)) cfg.wifiSsid = req->getParam("ssid", true)->value();
    if (req->hasParam("pass", true)) cfg.wifiPass = req->getParam("pass", true)->value();
    saveConfig();
    req->send(200, "text/html",
      "<!DOCTYPE html><html><body style='background:#0f172a;color:#e2e8f0;"
      "font-family:sans-serif;padding:30px;text-align:center'>"
      "<h2>Saved.</h2><p>Rebooting and connecting to <b>" + cfg.wifiSsid + "</b>...</p>"
      "<p>You can now disconnect from <b>PetFeeder-Setup</b> and rejoin your home WiFi.</p>"
      "</body></html>");
    delay(800);
    ESP.restart();
  });

  server.onNotFound([](AsyncWebServerRequest *req) {
    req->redirect("/");
  });

  server.begin();
}

// =====================================================================
// setup()
// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(150);
  Serial.println(F("\n--- Smart Pet Feeder v3 (forced WiFi) booting ---"));

  pinMode(PIN_TRIG, OUTPUT);
  pinMode(PIN_ECHO, INPUT);
  digitalWrite(PIN_TRIG, LOW);

  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  ESP32PWM::allocateTimer(2);
  ESP32PWM::allocateTimer(3);
  foodServo.setPeriodHertz(50);
  foodServo.attach(PIN_SERVO, SERVO_MIN_US, SERVO_MAX_US);
  writeServoAngle(SERVO_CLOSE_ANGLE);

  loadConfig();
  loadHistory();

  char host[24];
  nameFromMac(host, sizeof(host));
  WiFi.setHostname(host);

  cfg.wifiSsid = DEFAULT_WIFI_SSID;
  cfg.wifiPass = DEFAULT_WIFI_PASS;
  Serial.printf("[WiFi] Forced connect to '%s'...\n", cfg.wifiSsid.c_str());
  WiFi.mode(WIFI_STA);
  WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPass.c_str());
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - t0) < WIFI_TIMEOUT_MS) {
    delay(400);
    Serial.print('.');
  }
  Serial.println();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(F("[WiFi] FAILED -> falling back to setup portal."));
    WiFi.disconnect(true, true);
    delay(200);
    buildAndStartPortal();
    return;
  }

  Serial.print(F("[WiFi] OK. IP: "));  Serial.println(WiFi.localIP());
  Serial.print(F("[WiFi] Hostname: "));Serial.println(WiFi.getHostname());

  if (MDNS.begin("petfeeder")) {
    MDNS.addService("http", "tcp", 80);
    Serial.println(F("[mDNS] http://petfeeder.local/"));
  }

  configTime(GMT_OFFSET_SEC, DST_OFFSET_SEC, NTP_SERVER_1, NTP_SERVER_2);
  unsigned long t1 = millis();
  while (time(nullptr) < 1700000000 && (millis() - t1) < 6000) {
    delay(200);
  }
  timeSynced = (time(nullptr) > 1700000000);
  Serial.printf("[NTP] %s\n", timeSynced ? "synced" : "no sync (will retry)");

  buildAndStartMainServer();
  Serial.println(F("HTTP server started."));

  sendNtfy("Pet feeder online", String("IP: ") + WiFi.localIP().toString(), "low");
}

// =====================================================================
// loop()
// =====================================================================
void loop() {
  if (inSetupMode) {
    dnsServer.processNextRequest();
    delay(2);
    return;
  }

  ws.cleanupClients();
  updateLevel();
  publishTelemetry();
  updateDispenseState();
  pollSchedules();
  updateTodayCounter();
  supaPollCommands();

  if (!timeSynced && time(nullptr) > 1700000000) {
    timeSynced = true;
    Serial.println(F("[NTP] late sync"));
  }

  delay(5);
}
