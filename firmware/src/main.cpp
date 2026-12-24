// SunTracker firmware entry point: wiring only, logic lives in lib/core.
#include <Arduino.h>
#include <WiFi.h>
#include <Wire.h>

#include "angle_provider.h"
#include "anemometer.h"
#include "boot_info.h"
#include "control_loop.h"
#include "control_state_machine.h"
#include "ds3231_clock.h"
#include "esp_platform.h"
#include "littlefs_event_log.h"
#include "motion_controller.h"
#include "mpu6050_accel.h"
#include "nvs_settings_store.h"
#include "ota_update.h"
#include "panel_server.h"
#include "relays_gpio.h"
#include "site_net.h"
#include "sct013_current.h"
#include "settings.h"
#include "supply_watch.h"
#include "power_monitor.h"
#include "daily_summary.h"
#include "tick_scheduler.h"
#include "web_api.h"
#include "wind_monitor.h"
#include "bench_console.h"

// Default passwords come from an untracked secrets.h (see secrets.example.h); the placeholders are public.
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef DEFAULT_AP_PASSWORD
#define DEFAULT_AP_PASSWORD "suntracker-ap-dev"
#endif
#ifndef DEFAULT_PANEL_PASSWORD
#define DEFAULT_PANEL_PASSWORD "suntracker-dev"
#endif

#ifndef FW_VERSION
#define FW_VERSION "0.0.0-dev"
#endif

namespace {

constexpr uint32_t kWatchdogTimeoutSec = 5;
constexpr int kPinI2cSda = 21;
constexpr int kPinI2cScl = 22;
constexpr int kPinSupply = 34;
// Supply divider on the board (5 V rail to the ADC). The real ratio is fixed by the PCB (hardware
// phase); below 1 V at the pin the divider is treated as not fitted and the watch stays off.
constexpr float kSupplyDividerRatio = 2.0f;
constexpr float kSupplyPinPresentV = 1.0f;
constexpr int kPinBattery = 35;        // cycle 023: Li-ion cell through a 1:2 divider (ADC1, input only)
constexpr int kPinChargerIn = 36;      // cycle 023: charger input (mains side, 5 V) through a 1:2 divider
constexpr float kBatteryDividerRatio = 2.0f;
constexpr float kChargerDividerRatio = 2.0f;

drivers::EspTime espTime;
drivers::EspRandom espRandom;
drivers::RelaysGpio relays;
drivers::Mpu6050Accel accel;
drivers::Ds3231Clock rtcClock;
drivers::NvsSettingsStore nvs;
drivers::LittleFsEventLog eventLog(rtcClock, espTime);
settings::SettingsStore settingsStore(nvs);
settings::Settings cfg;
settings::SupplyWatch supplyWatch;
power::PowerMonitor powerMonitor;
events::DailySummary dailySummary;  // cycle 025
float trackErrDeg = -1.0f;          // distance to the target in Auto, -1 when there is none
bool lastAngleWarn = false;
bool lastAngleOk = true;
angle::AngleProvider angleProvider(accel);
motion::MotionController* motionCtl = nullptr;  // created in setup(), after the relays are forced off
control::ControlStateMachine* controller = nullptr;
drivers::Anemometer anemometer;
drivers::OtaUpdate otaUpdate;
drivers::SiteNet siteNet;
net::NetConfig netCfg;
control::FaultCode lastNotifiedFault = control::FaultCode::None;
bool panelStarted = false;
drivers::Sct013Current currentSensor;
wind::WindMonitor windMonitor;
webapi::Auth auth(espRandom);
webapi::WebApi* webApi = nullptr;
web::PanelServer* panel = nullptr;
int64_t cachedUtc = 0;       // the DS3231 is read once a second, in between the time is extrapolated
uint32_t cachedUtcAtMs = 0;
bool cachedClockValid = false;
core::ControlLoop controlLoop;
core::TickScheduler controlTick(0, core::kControlPeriodMs);
core::ResetReason resetReason = core::ResetReason::Unknown;
uint32_t lastSupplyMs = 0;
uint32_t lastPowerMs = 0;

motion::Timing timingFrom(const settings::Settings& s) {
    motion::Timing t;
    t.stopSettleMs = s.stopSettleMs;
    t.minMoveGapMs = s.minMoveGapMs;
    t.maxMoveMs = s.maxMoveMs;
    t.currentPresent = s.currentPresent;
    t.zeroCurrentA = s.zeroCurrentA;
    return t;
}

// Mean of 16 readings: one ADC sample of an ESP32 is noisy.
float averagedVolts(int pin, float ratio) {
    uint32_t sum = 0;
    for (int i = 0; i < 16; ++i) sum += analogReadMilliVolts(pin);
    return sum / 16.0f / 1000.0f * ratio;
}

float supplyVolts() { return analogReadMilliVolts(kPinSupply) / 1000.0f * kSupplyDividerRatio; }

uint32_t restartAtMs = 0;                 // cycle 021: 0 = no restart asked
constexpr uint32_t kRestartDelayMs = 1500;  // shorter than stopSettleMs (3 s min 1 s), so no move starts meanwhile

int64_t utcNow() { return cachedClockValid ? cachedUtc + (espTime.nowMs() - cachedUtcAtMs) / 1000 : 0; }

}  // namespace

// Cycle 023: a power event goes to the log and to the phone. A restored message forgets the lost one, so the next outage is told again.
void handlePowerEvents(uint8_t ev, uint32_t now) {
    struct Item { uint8_t bit; const char* key; const char* forget; const char* log; const char* textFa; };
    static const Item items[] = {
        {power::kMainsLost, "power:mains-lost", nullptr, "power: mains lost", "برق شهر قطع شد؛ دستگاه روی باتری کار می‌کند"},
        {power::kMainsRestored, "power:mains-back", "power:mains-lost", "power: mains restored", "برق شهر دوباره وصل شد"},
        {power::kBatteryLow, "power:battery-low", nullptr, "power: battery low", "باتری کم است"},
        {power::kBatteryCritical, "power:battery-critical", nullptr, "power: battery critical", "باتری تقریباً خالی است"},
        {power::kBatteryRecovered, "power:battery-ok", "power:battery-low", "power: battery recovered", "باتری به حالت عادی برگشت"},
    };
    for (const Item& it : items) {
        if (!(ev & it.bit)) continue;
        char detail[64];
        snprintf(detail, sizeof(detail), "%s (%.2f V, %d%%)", it.log, static_cast<double>(powerMonitor.info().batteryV), powerMonitor.info().percent);
        eventLog.append(hal::EventType::StateChange, detail);
        if (it.bit == power::kMainsRestored) siteNet.forget("power:mains-back");
        if (it.bit == power::kMainsLost) siteNet.forget("power:mains-back");
        if (it.bit == power::kBatteryRecovered) siteNet.forget("power:battery-critical");
        if (it.forget) siteNet.forget(it.forget);
        siteNet.notify(it.key, net::formatNotification(panel->ssid(), it.textFa, utcNow(), cfg.tzOffsetMin), now);
    }
}

void setup() {
    // R4: relays off before anything else runs. Keep this the first line.
    drivers::RelaysGpio::forceOffAtBoot();

    drivers::startWatchdog(kWatchdogTimeoutSec);
    resetReason = drivers::readResetReason();

    Serial.begin(115200);
    char banner[96];
    core::formatBootBanner(banner, sizeof(banner), FW_VERSION, resetReason);
    Serial.printf("I %s\n", banner);

    Wire.begin(kPinI2cSda, kPinI2cScl);
    Wire.setTimeOut(20);  // ms; a missing sensor must not stall the control tick
    accel.begin();

    if (!eventLog.begin()) Serial.println("E event log: flash not usable, events are not stored");
    settingsStore.load(cfg, &eventLog);  // defaults + an event if nothing valid is stored
    angleProvider.loadFrom(nvs);         // the calibration, if one was saved
#ifdef OTA_SIGN_KEY
    otaUpdate.setSignKey(OTA_SIGN_KEY);  // cycle 021: only files signed with this key are installed
#endif
    otaUpdate.bootCheck(&eventLog);      // probation after an update; rolls back and restarts if the new image keeps failing
    eventLog.append(hal::EventType::PowerUp, core::resetReasonName(resetReason));  // R7

    motionCtl = new motion::MotionController(relays, timingFrom(cfg), espTime.nowMs());  // R9: starts settling
    motionCtl->setEventLog(&eventLog);
    controller = new control::ControlStateMachine(*motionCtl, cfg, &eventLog);
    anemometer.begin();
    if (cfg.currentPresent) currentSensor.begin(cfg.currentFactor);  // module 009

    net::load(nvs, netCfg);  // site Wi-Fi and Bale settings (module 011), empty until configured
    siteNet.apply(netCfg);

    webapi::Deps deps(*controller, cfg, settingsStore, nvs, angleProvider, rtcClock, eventLog, windMonitor, auth);
    deps.fwVersion = FW_VERSION;
    deps.defaultPassword = DEFAULT_PANEL_PASSWORD;
    deps.clockValid = [] { return cachedClockValid; };
    deps.utcNow = utcNow;
    deps.readLog = [](char* buf, size_t len, size_t n) { return eventLog.readLatest(buf, len, n); };
    deps.onNetworkChanged = [] {
        net::load(nvs, netCfg);
        siteNet.apply(netCfg);
    };
    deps.netInfo = [] {
        webapi::NetInfo n;
        n.connected = siteNet.connected();
        snprintf(n.ip, sizeof(n.ip), "%s", siteNet.ip());
        n.lastNotify = siteNet.lastNotify();
        n.rssiDbm = n.connected ? WiFi.RSSI() : 0;
        return n;
    };
    deps.sendTestMessage = [] {  // queued, not sent here: a request must never wait for the internet
        return siteNet.notify("test:" + std::to_string(millis()), "SunTracker: پیام آزمایشی", millis());  // a unique key: tests are never merged
    };
    deps.startWifiScan = [] {
        if (WiFi.scanComplete() != WIFI_SCAN_RUNNING) {
            WiFi.scanDelete();
            WiFi.scanNetworks(true);  // asynchronous: returns at once
        }
    };
    deps.wifiScan = [] {
        webapi::WifiScan s;
        const int n = WiFi.scanComplete();
        if (n == WIFI_SCAN_RUNNING) {
            s.state = 1;
        } else if (n >= 0) {
            s.state = 2;
            for (int i = 0; i < n; ++i) s.networks.push_back({WiFi.SSID(i).c_str(), WiFi.RSSI(i), WiFi.encryptionType(i) != WIFI_AUTH_OPEN});
            net::tidyScan(s.networks);
        }
        return s;
    };
    deps.logBytes = [] { return eventLog.storedBytes(); };
    deps.powerInfo = [] { return powerMonitor.info(); };
    deps.onRestart = [] {  // relays off first; the chip restarts from loop() after the relays have settled
        motionCtl->emergencyStop(espTime.nowMs(), "restart requested");
        restartAtMs = espTime.nowMs() + kRestartDelayMs;
    };
    deps.onSettingsChanged = [] {
        motionCtl->setTiming(timingFrom(cfg));
        if (cfg.currentPresent) currentSensor.begin(cfg.currentFactor);
    };
    webApi = new webapi::WebApi(deps);
    panel = new web::PanelServer(*webApi);
    panel->setLogCsv(&eventLog, [] { return static_cast<int>(cfg.tzOffsetMin); }, utcNow);
    const char* apPassword = strlen(cfg.apPassword) >= 8 ? cfg.apPassword : DEFAULT_AP_PASSWORD;
    panel->setOta(&otaUpdate, &eventLog);
    if (panel->begin(apPassword)) {
        panelStarted = true;
        Serial.printf("I hotspot %s up, panel at http://192.168.4.1/\n", panel->ssid());
    } else {
        Serial.println("E hotspot failed to start; the controller keeps working without the panel");  // R8
    }

    controlTick = core::TickScheduler(espTime.nowMs(), core::kControlPeriodMs);
    lastSupplyMs = espTime.nowMs();
    lastPowerMs = lastSupplyMs;
}

void loop() {
    drivers::feedWatchdog();
    const uint32_t now = espTime.nowMs();
    panel->lock();  // the web handlers run in another task; they see the control state only between ticks
    const bool tickDue = controlTick.due(now);
    if (tickDue && otaUpdate.updating()) {
        // While a firmware image is written the actuator stays off and nothing new is started (module 010 R2).
        if (motionCtl->running()) motionCtl->emergencyStop(now, "firmware update");
    } else if (tickDue) {
        angleProvider.sample();
        if (now - cachedUtcAtMs >= 1000 || cachedUtcAtMs == 0) {
            cachedClockValid = !rtcClock.lostPower();
            cachedUtc = cachedClockValid ? rtcClock.utc() : 0;
            cachedUtcAtMs = now;
        }
        control::Inputs in;
        in.angleDeg = angleProvider.angleDeg();
        in.angleOk = angleProvider.ok();
        in.angleOutOfRange = angleProvider.outOfRange();
        in.angleFresh = angleProvider.freshInRange();
        if (in.angleFresh && !in.angleOk) angleProvider.liveAngle(in.angleDeg);  // fault latched: the average is empty, use the live angle
        in.calibrated = angleProvider.calibrated();
        in.clockValid = cachedClockValid;
        in.utcEpoch = utcNow();
        uint32_t pulses[16];
        for (size_t n; (n = anemometer.drain(pulses, 16)) > 0;)
            for (size_t i = 0; i < n; ++i) windMonitor.feed(pulses[i]);
        const wind::Config wc{cfg.anemometerFactor, cfg.windStowKmh, cfg.windStowDelayS, cfg.windReturnKmh, cfg.windReturnMin};
        const wind::Result wr = windMonitor.update(now, micros(), wc);
        if (wr.stowStarted || wr.stowEnded) {
            char detail[48];
            snprintf(detail, sizeof(detail), "wind stow %s, peak %.0f km/h", wr.stowStarted ? "start" : "end", static_cast<double>(wr.peakKmh));
            eventLog.append(hal::EventType::StateChange, detail);
            if (wr.stowStarted) siteNet.notify("wind", net::formatNotification(panel->ssid(), "باد شدید — حالت ایمن", utcNow(), cfg.tzOffsetMin), now);
            if (wr.stowEnded) {
                siteNet.forget("wind");  // the next storm is told again
                siteNet.notify("wind-end", net::formatNotification(panel->ssid(), "باد آرام شد؛ ردیابی دوباره شروع می‌شود", utcNow(), cfg.tzOffsetMin), now);
            }
        }
        if (wr.sensorFault || wr.sensorOk) {  // cycle 024
            eventLog.append(hal::EventType::StateChange, wr.sensorFault ? "wind sensor fault: unbelievable readings" : "wind sensor readings believable again");
            if (wr.sensorFault) {
                siteNet.forget("wind-sensor-ok");
                siteNet.notify("wind-sensor", net::formatNotification(panel->ssid(), "بادسنج خطا می‌دهد (سرعت غیرممکن یا نوسان شدید)؛ سیم و بادسنج را بررسی کنید", utcNow(), cfg.tzOffsetMin), now);
            } else {
                siteNet.forget("wind-sensor");
                siteNet.notify("wind-sensor-ok", net::formatNotification(panel->ssid(), "بادسنج دوباره عادی کار می‌کند", utcNow(), cfg.tzOffsetMin), now);
            }
        }
        in.windStow = windMonitor.stow();
        in.currentA = cfg.currentPresent ? currentSensor.rmsAmps() : 0.0f;  // optional module 009
        if (drivers::benchRawActive()) {
            // `raw on` over USB: the host owns the relay pins, nothing else may touch them
        } else if (drivers::benchDirectMotion()) {
            motionCtl->tick(now, in.angleDeg, in.currentA);  // relay bench tests drive the motion layer directly
        } else {
            controller->tick(now, in);  // also ticks the MotionController
        }
        if (!angleProvider.ok() && lastAngleOk) {  // cycle 033: the log says WHY the sensor was declared bad
            char why[72];
            if (strcmp(angleProvider.faultCause(), "gravity") == 0)
                snprintf(why, sizeof(why), "angle fault cause: impossible gravity (|g|=%.2f)", static_cast<double>(angleProvider.lastBadMagnitude()));
            else
                snprintf(why, sizeof(why), "angle fault cause: sensor did not answer (i2c)");
            eventLog.append(hal::EventType::StateChange, why);
        }
        if (angleProvider.takeAutoRecovery()) {
            char d[64];
            snprintf(d, sizeof(d), "angle sensor auto recovered after 30 s, count %u", static_cast<unsigned>(angleProvider.autoRecoveries()));
            eventLog.append(hal::EventType::StateChange, d);
            siteNet.forget("fault:angle-sensor");
            siteNet.notify("angle-recovered", net::formatNotification(panel->ssid(), "سنسور زاویه برگشت؛ ردیابی ادامه پیدا می‌کند", utcNow(), cfg.tzOffsetMin), now);
        }
        lastAngleOk = angleProvider.ok();
        controlLoop.tick(now);
        const control::Status st = controller->status(now);  // a new fault goes to the phone (module 011)
        trackErrDeg = (st.state == control::ActiveState::Auto && !st.angleWarning) ? fabsf(st.angleDeg - st.targetDeg) : -1.0f;
        if (st.angleWarning != lastAngleWarn) {  // cycle 025: it used to be visible on the panel only
            lastAngleWarn = st.angleWarning;
            char d[48];
            snprintf(d, sizeof(d), "angle warning %s (%.1f deg)", st.angleWarning ? "start" : "end", static_cast<double>(st.angleDeg));
            eventLog.append(hal::EventType::StateChange, d);
        }
        if (st.fault != lastNotifiedFault) {
            // A cleared fault that comes back later is a new event: it must not be merged with the old one.
            if (st.fault == control::FaultCode::None) siteNet.forget(std::string("fault:") + control::faultName(lastNotifiedFault));
            lastNotifiedFault = st.fault;
            if (st.fault != control::FaultCode::None) {
                siteNet.notify(std::string("fault:") + control::faultName(st.fault), net::formatNotification(panel->ssid(), webapi::statusTextFa(st.text, 0).c_str(), utcNow(), cfg.tzOffsetMin), now);
            }
        }
    }
    if (now - lastSupplyMs >= 1000) {  // R8
        lastSupplyMs = now;
        const float volts = supplyVolts();
        if (volts / kSupplyDividerRatio >= kSupplyPinPresentV && supplyWatch.onSecond(volts, cfg.supplyLowV)) {
            char detail[40];
            snprintf(detail, sizeof(detail), "supply %.2f V below %.2f V", static_cast<double>(volts), static_cast<double>(cfg.supplyLowV));
            eventLog.append(hal::EventType::SupplyLow, detail);
        }
    }
    if (now - lastPowerMs >= 1000 && cachedClockValid) {  // cycle 025: one summary line per local day
        char line[96];
        const float bv = powerMonitor.info().batteryKnown ? powerMonitor.info().batteryV : 0.0f;
        if (dailySummary.onSecond((cachedUtc + cfg.tzOffsetMin * 60LL) / 86400, motionCtl->moveCount(), motionCtl->runMsTotal(), windMonitor.speedKmh(), bv, trackErrDeg, line, sizeof(line)))
            eventLog.append(hal::EventType::StateChange, line);
    }
    if (now - lastPowerMs >= 1000) {  // cycle 023: battery and mains
        lastPowerMs = now;
        const float chargerV = averagedVolts(kPinChargerIn, kChargerDividerRatio);
        const uint8_t pe = powerMonitor.onSecond(averagedVolts(kPinBattery, kBatteryDividerRatio), chargerV, true);
        if (pe != power::kNone) handlePowerEvents(pe, now);
    }
    eventLog.service();
    siteNet.service(now, rtcClock, cachedClockValid, &eventLog, cfg.clockAuto);
    otaUpdate.confirmIfHealthy(now, panelStarted && controlLoop.ticks() > 100, &eventLog);
    if (restartAtMs != 0 && static_cast<int32_t>(now - restartAtMs) >= 0) {
        motionCtl->emergencyStop(now, "restart");  // both relays are released while the chip is still running
        eventLog.flush();
        ESP.restart();
    }
    if (otaUpdate.restartDue(now)) {
        eventLog.flush();
        ESP.restart();
    }
    panel->unlock();
    panel->service();  // DNS answers for the captive portal (outside the lock)
    drivers::benchConsolePoll({FW_VERSION, core::resetReasonName(resetReason), now, controlLoop.ticks(),
                               controlLoop.lastTickMs(), &accel, &angleProvider, motionCtl, &cfg, &settingsStore, &rtcClock, controller,
                               &eventLog, &windMonitor, &anemometer, &currentSensor, &relays, &powerMonitor});
    delay(1);
}
