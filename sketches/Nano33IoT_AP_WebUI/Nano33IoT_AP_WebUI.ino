/*
  Nano 33 IoT — MoldBeGone (AP + Web UI)
  Board: Arduino Nano 33 IoT (u-blox NINA-W102)
  Sensor: DHT22 (AM2302)
  Actuator: Relay module controlling a dehumidifier (ensure 3.3V logic compatibility)

  Behavior (remediation-focused):
    - Start a fixed dehumidifier cycle when filtered RH ≥ 50%.
    - Each cycle runs for a hard 123 minutes; never stop early.
    - Enforce a 20-minute cooldown after each run to avoid short-cycling.
    - Host a local Wi‑Fi Access Point with a tiny web UI and a JSON endpoint.

  AP/Web:
    - SSID: MoldBeGone-AP (configurable)
    - Password: 8+ chars required by NINA firmware; default provided below
    - HTTP endpoints:
        /            : Simple dashboard UI
        /status.json  : Machine-readable status

  Notes:
    - The Nano 33 IoT is 3.3V. Use relay modules that accept 3.3V logic, or a driver stage.
    - Install libraries: WiFiNINA, Adafruit DHT sensor library.
*/

#include <DHT.h>
#include <WiFiNINA.h>

// ----------------------- Configuration -----------------------
static const uint8_t DHT_PIN = 2;             // DHT22 signal pin
static const uint8_t RELAY_PIN = 7;           // Relay control pin

// Set to true if your relay is active-HIGH; many modules are active-LOW.
static const bool RELAY_ACTIVE_HIGH = false;

// Remediation threshold: assertive but human-friendly. Adjustable at runtime via web UI.
static float gHumidityThreshold = 50.0f; // %RH
static const float THRESHOLD_MIN = 35.0f; // clamp lower bound
static const float THRESHOLD_MAX = 70.0f; // clamp upper bound

// Fixed cycle and cooldown windows.
static const unsigned long RUN_DURATION_MS = 123UL * 60UL * 1000UL; // 123 minutes
static const unsigned long COOLDOWN_MS    = 20UL  * 60UL * 1000UL; // 20 minutes

// DHT22 sampling cadence and smoothing.
static const unsigned long SAMPLE_PERIOD_MS = 3000UL; // 3 seconds
static const float SMOOTHING_ALPHA = 0.25f;

// Status print interval (0 disables Serial status).
static const unsigned long STATUS_EVERY_MS = 30000UL;

// Access Point settings (change as desired)
static const char* AP_SSID = "MoldBeGone-AP";
static const char* AP_PASS = "DryTheShed";   // Must be >= 8 chars for WPA2
static const uint8_t AP_CHANNEL = 6;          // Common 2.4GHz channel
// -------------------------------------------------------------

#define DHTTYPE DHT22
DHT dht(DHT_PIN, DHTTYPE);

WiFiServer server(80);

enum class ControllerState : uint8_t {
	IDLE = 0,
	RUNNING,
	COOLDOWN
};

static ControllerState controllerState = ControllerState::IDLE;

static unsigned long runStartMs = 0;
static unsigned long cooldownStartMs = 0;
static unsigned long lastSampleMs = 0;
static unsigned long lastStatusMs = 0;

static float lastHumidityRaw = NAN;
static float humidityFiltered = NAN;
static float lastTempRawC = NAN;
static float triggerHumidity = NAN;    // humidity at cycle start (filtered)
static float triggerTempC = NAN;       // temperature at cycle start

static inline void setRelay(const bool on) {
	const uint8_t level = (RELAY_ACTIVE_HIGH ? (on ? HIGH : LOW) : (on ? LOW : HIGH));
	digitalWrite(RELAY_PIN, level);
	digitalWrite(LED_BUILTIN, on ? HIGH : LOW);
}

static inline bool isRelayOn() {
	const uint8_t expectedOnLevel = (RELAY_ACTIVE_HIGH ? HIGH : LOW);
	return digitalRead(RELAY_PIN) == expectedOnLevel;
}

static void startRun(const unsigned long nowMs) {
	runStartMs = nowMs;
	controllerState = ControllerState::RUNNING;
	setRelay(true);
    // Record trigger conditions at the moment we commit to a run
    triggerHumidity = humidityFiltered;
    triggerTempC = lastTempRawC;
	Serial.println(F("[RUN] Dehumidifier ON — 123-minute remediation cycle started."));
}

static void endRunAndCooldown(const unsigned long nowMs) {
	setRelay(false);
	cooldownStartMs = nowMs;
	controllerState = ControllerState::COOLDOWN;
	Serial.println(F("[RUN] Dehumidifier OFF — entering cooldown."));
}

static void maybePrintStatus(const unsigned long nowMs) {
	if (STATUS_EVERY_MS == 0) return;
	if (nowMs - lastStatusMs < STATUS_EVERY_MS) return;
	lastStatusMs = nowMs;

	Serial.print(F("[STATUS] State="));
	switch (controllerState) {
		case ControllerState::IDLE:     Serial.print(F("IDLE")); break;
		case ControllerState::RUNNING:  Serial.print(F("RUNNING")); break;
		case ControllerState::COOLDOWN: Serial.print(F("COOLDOWN")); break;
	}
	Serial.print(F(" | RH_raw="));
	if (isnan(lastHumidityRaw)) Serial.print(F("NaN"));
	else Serial.print(lastHumidityRaw, 1);

	Serial.print(F("% | RH_filt="));
	if (isnan(humidityFiltered)) Serial.print(F("NaN"));
	else Serial.print(humidityFiltered, 1);

	Serial.print(F("% | Relay="));
	Serial.println(isRelayOn() ? F("ON") : F("OFF"));
}

static const char* stateToString(const ControllerState s) {
	switch (s) {
		case ControllerState::IDLE: return "IDLE";
		case ControllerState::RUNNING: return "RUNNING";
		case ControllerState::COOLDOWN: return "COOLDOWN";
	}
	return "UNKNOWN";
}

static float clampf(const float v, const float lo, const float hi) {
    if (isnan(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}

static void handleHttpClient(WiFiClient& client) {
	// Basic, tolerant HTTP request reader
	client.setTimeout(1000);
	String req = client.readStringUntil('\n'); // request line
	// Consume and discard the rest of headers
	while (client.connected()) {
		String line = client.readStringUntil('\n');
		if (line.length() <= 1) break; // blank line
	}

	// Parse request path from the first line: e.g., "GET /path HTTP/1.1"
    String path = "/";
    String query = "";
	{
		int firstSpace = req.indexOf(' ');
		int secondSpace = (firstSpace >= 0) ? req.indexOf(' ', firstSpace + 1) : -1;
		if (firstSpace >= 0 && secondSpace > firstSpace) {
            String full = req.substring(firstSpace + 1, secondSpace);
            int qIdx = full.indexOf('?');
            if (qIdx >= 0) { path = full.substring(0, qIdx); query = full.substring(qIdx + 1); }
            else { path = full; }
		}
	}

    // Action endpoint: e.g., /action?start=1 | /action?stop=1 | /action?threshold=55
    if (path == "/action") {
        // parse simple key=value pairs separated by '&'
        bool didSomething = false;
        int pos = 0;
        while (pos >= 0 && pos < (int)query.length()) {
            int amp = query.indexOf('&', pos);
            String pair = (amp >= 0) ? query.substring(pos, amp) : query.substring(pos);
            int eq = pair.indexOf('=');
            String key = (eq >= 0) ? pair.substring(0, eq) : pair;
            String val = (eq >= 0) ? pair.substring(eq + 1) : "";
            key.trim(); val.trim();

            if (key == "start") {
                // Only if not already running or cooling
                if (controllerState == ControllerState::IDLE) {
                    startRun(millis());
                    didSomething = true;
                }
            } else if (key == "stop") {
                // Emergency stop: immediately end run and go to cooldown
                if (controllerState == ControllerState::RUNNING) {
                    endRunAndCooldown(millis());
                    didSomething = true;
                }
            } else if (key == "threshold") {
                float t = val.toFloat();
                if (t > 0.0f) {
                    gHumidityThreshold = clampf(t, THRESHOLD_MIN, THRESHOLD_MAX);
                    didSomething = true;
                }
            }

            if (amp < 0) break; else pos = amp + 1;
        }

        client.println(F("HTTP/1.1 200 OK"));
        client.println(F("Content-Type: application/json"));
        client.println(F("Cache-Control: no-store"));
        client.println();
        client.print(F("{\"ok\":")); client.print(didSomething ? F("true") : F("false"));
        client.print(F(",\"threshold\":")); client.print(gHumidityThreshold, 1);
        client.print(F("}"));
        return;
    }

	if (path == "/status.json") {
		client.println(F("HTTP/1.1 200 OK"));
		client.println(F("Content-Type: application/json"));
		client.println(F("Cache-Control: no-store"));
		client.println();
		client.print(F("{\"state\":\""));
		client.print(stateToString(controllerState));
		client.print(F("\",\"humidity_raw\":"));
		if (isnan(lastHumidityRaw)) client.print(F("null")); else client.print(lastHumidityRaw, 1);
		client.print(F(",\"humidity_filtered\":"));
		if (isnan(humidityFiltered)) client.print(F("null")); else client.print(humidityFiltered, 1);
		client.print(F(",\"temperature_c\":"));
		if (isnan(lastTempRawC)) client.print(F("null")); else client.print(lastTempRawC, 1);
		client.print(F(",\"relay\":\""));
		client.print(isRelayOn() ? "ON" : "OFF");
		client.print(F("\",\"uptime_ms\":"));
		client.print(millis());
        client.print(F(",\"threshold_on\":"));
        client.print(gHumidityThreshold, 1);
		client.print(F(",\"run_minutes\":123,\"cooldown_minutes\":20"));
		client.print(F(",\"trigger_humidity\":"));
		if (isnan(triggerHumidity)) client.print(F("null")); else client.print(triggerHumidity, 1);
		client.print(F(",\"trigger_temperature_c\":"));
		if (isnan(triggerTempC)) client.print(F("null")); else client.print(triggerTempC, 1);
		client.print(F("}"));
		return;
	}

	// Default route: simple HTML dashboard
	client.println(F("HTTP/1.1 200 OK"));
	client.println(F("Content-Type: text/html; charset=utf-8"));
	client.println(F("Cache-Control: no-store"));
	client.println();
	client.println(F(
		"<!DOCTYPE html><html><head><meta name=viewport content=\"width=device-width, initial-scale=1\">"
		"<title>MoldBeGone</title>"
		"<style>"
		"body{font-family:-apple-system,system-ui,Segoe UI,Roboto,Helvetica,Arial,sans-serif;margin:12px;background:#0b0d12;color:#e5e7eb;}"
		".wrap{max-width:520px;margin:0 auto;}"
		".card{background:#111827;border:1px solid #1f2937;border-radius:12px;padding:14px;margin:10px 0;box-shadow:0 1px 2px rgba(0,0,0,.2);}"
		"h2{margin:8px 0 10px 0;font-size:18px;color:#f9fafb;}"
		".big{font-size:44px;font-weight:800;letter-spacing:-.5px;color:#f9fafb;} .unit{font-size:18px;color:#9ca3af;margin-left:6px;}"
		".label{color:#9ca3af;font-size:13px;margin-bottom:6px;}"
		".row{display:flex;justify-content:space-between;align-items:center;margin:.35rem 0;}"
		".state{font-weight:700;} .ok{color:#34d399;} .warn{color:#f59e0b;} .bad{color:#f87171;}"
		"input,button{font-size:14px;} input{width:90px;background:#111827;color:#e5e7eb;border:1px solid #374151;border-radius:6px;padding:6px;}"
		"button{background:#2563eb;color:#fff;border:none;border-radius:6px;padding:8px 10px;margin-left:6px;}"
		".danger{background:#dc2626;} .muted{color:#9ca3af;}"
		"</style></head><body><div class=wrap>"
		"<h2>MoldBeGone — Shed Dehumidifier</h2>"
		"<div class=card>"
			"<div class=label>Humidity</div>"
			"<div class=big><span id=hcur>--</span><span class=unit>%</span></div>"
			"<div class=label style=\"margin-top:10px;\">Temperature</div>"
			"<div class=big><span id=tcur>--</span><span class=unit>°C</span></div>"
		"</div>"
		"<div class=card>"
			"<div class=row><div>State</div><div id=state class=state>...</div></div>"
			"<div class=row><div>Relay</div><div id=relay>...</div></div>"
			"<div class=row><div>Threshold</div><div><span id=th>...</span></div></div>"
			"<div class=row><div class=muted>Adjust</div><div><input id=thInput type=number min=35 max=70 step=1> % <button id=thSet>Set</button></div></div>"
			"<div class=row><div>Controls</div><div><button id=btnStart>Start</button><button id=btnStop class=danger>Emergency Stop</button></div></div>"
			"<div class=row><div>Run / Cooldown</div><div>123 min / 20 min</div></div>"
		"</div>"
		"<div class=card>"
			"<div class=label>Last Trigger Conditions</div>"
			"<div class=row><div>Humidity</div><div id=thtrig>...</div></div>"
			"<div class=row><div>Temperature</div><div id=tttrig>...</div></div>"
			"<div class=row><div>Humidity (raw)</div><div id=hraw>...</div></div>"
			"<div class=row><div>Humidity (filtered)</div><div id=hfilt>...</div></div>"
		"</div>"
		"<script>\n"
		"function $(id){return document.getElementById(id);} function setText(id,val){var el=$(id); if(el) el.textContent=val;}\n"
		"async function poll(){\n"
		" try{const r=await fetch('/status.json',{cache:'no-store'}); const j=await r.json();\n"
		"  var s=$('state'); if(s){ s.textContent=j.state||'--'; s.className='state '+(j.state==='RUNNING'?'ok':(j.state==='COOLDOWN'?'warn':'')); }\n"
		"  setText('hcur', (j.humidity_filtered==null?'--':j.humidity_filtered.toFixed(1)));\n"
		"  setText('tcur', (j.temperature_c==null?'--':j.temperature_c.toFixed(1)));\n"
		"  setText('hraw', (j.humidity_raw==null?'--':(j.humidity_raw.toFixed(1)+'%')));\n"
		"  setText('hfilt', (j.humidity_filtered==null?'--':(j.humidity_filtered.toFixed(1)+'%')));\n"
		"  setText('relay', j.relay||'--');\n"
		"  setText('th', (j.threshold_on==null?'--':(j.threshold_on.toFixed(1)+'%')));\n"
		"  if(document.activeElement!==$('thInput') && $('thInput')){$('thInput').value=(j.threshold_on==null?'':j.threshold_on.toFixed(0));}\n"
		"  setText('thtrig', (j.trigger_humidity==null?'--':(j.trigger_humidity.toFixed(1)+'%')));\n"
		"  setText('tttrig', (j.trigger_temperature_c==null?'--':(j.trigger_temperature_c.toFixed(1)+'°C')));\n"
		" }catch(e){}\n"
		"}\n"
		"setInterval(poll,2000); poll();\n"
		"$('thSet').onclick=async function(){ var v=parseFloat($('thInput').value); if(!isNaN(v)){ await fetch('/action?threshold='+encodeURIComponent(v),{cache:'no-store'}); }};\n"
		"$('btnStart').onclick=async function(){ await fetch('/action?start=1',{cache:'no-store'}); };\n"
		"$('btnStop').onclick=async function(){ if(confirm('Emergency Stop will cut power and may damage compressor. Proceed?')){ await fetch('/action?stop=1',{cache:'no-store'}); } };\n"
		"</script></div></body></html>"));
}

static void startAccessPoint() {
	// For some NINA firmwares, beginAP with channel is available; we handle both forms.
	int status = WL_IDLE_STATUS;
	// Try channel variant first if present in library
	status = WiFi.beginAP(AP_SSID, AP_PASS, AP_CHANNEL);
	if (status != WL_AP_LISTENING && status != WL_CONNECTED) {
		// Fallback to function variant without channel
		status = WiFi.beginAP(AP_SSID, AP_PASS);
	}
	if (status != WL_AP_LISTENING && status != WL_CONNECTED) {
		Serial.println(F("[WIFI] beginAP failed. Check firmware and credentials."));
	} else {
		Serial.print(F("[WIFI] AP started: ")); Serial.println(AP_SSID);
		IPAddress ip = WiFi.localIP();
		Serial.print(F("[WIFI] AP IP: ")); Serial.println(ip);
	}
}

void setup() {
	pinMode(RELAY_PIN, OUTPUT);
	pinMode(LED_BUILTIN, OUTPUT);
	setRelay(false);

	Serial.begin(115200);
	while (!Serial && millis() < 2000) { /* wait briefly for USB */ }
	Serial.println(F("\nNano 33 IoT — MoldBeGone (AP + Web UI)"));

	// Check NINA firmware version (optional but helpful when debugging)
	if (WiFi.status() == WL_NO_MODULE) {
		Serial.println(F("[WIFI] Communication with WiFi module failed!"));
	}
	String fv = WiFi.firmwareVersion();
	Serial.print(F("[WIFI] NINA firmware: ")); Serial.println(fv);

	Serial.println(F("Initializing DHT22..."));
	dht.begin();

	startAccessPoint();
	server.begin();
	Serial.println(F("[HTTP] Server listening on port 80"));
}

void loop() {
	const unsigned long nowMs = millis();

	// Sample humidity on schedule
	if (nowMs - lastSampleMs >= SAMPLE_PERIOD_MS) {
		lastSampleMs = nowMs;

		const float h = dht.readHumidity();
		const float tC = dht.readTemperature();
		if (!isnan(h) && h >= 0.0f && h <= 100.0f) {
			lastHumidityRaw = h;
			if (isnan(humidityFiltered)) {
				humidityFiltered = h; // seed filter
			} else {
				humidityFiltered = (SMOOTHING_ALPHA * h) + ((1.0f - SMOOTHING_ALPHA) * humidityFiltered);
			}
		} else {
			Serial.println(F("[SENSOR] Humidity read failed, keeping previous value."));
		}

		if (!isnan(tC) && tC > -40.0f && tC < 85.0f) {
			lastTempRawC = tC;
		} else {
			Serial.println(F("[SENSOR] Temperature read failed, keeping previous value."));
		}
	}

    // State machine
	switch (controllerState) {
		case ControllerState::IDLE: {
            if (!isnan(humidityFiltered) && humidityFiltered >= gHumidityThreshold) {
				startRun(nowMs);
			}
			break;
		}
		case ControllerState::RUNNING: {
			if (nowMs - runStartMs >= RUN_DURATION_MS) {
				endRunAndCooldown(nowMs);
			}
			break;
		}
		case ControllerState::COOLDOWN: {
			if (nowMs - cooldownStartMs >= COOLDOWN_MS) {
				controllerState = ControllerState::IDLE;
				Serial.println(F("[COOLDOWN] Complete — back to IDLE."));
			}
			break;
		}
	}

	// Handle HTTP clients
	WiFiClient client = server.available();
	if (client) {
		// crude keepalive: handle one request then close
		handleHttpClient(client);
		client.stop();
	}

	maybePrintStatus(nowMs);
}


