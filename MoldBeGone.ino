/*
  MoldBeGone — Remediation Dehumidifier Controller
  Board: Arduino Uno
  Sensor: DHT22 (AM2302)
  Actuator: Relay module controlling a dehumidifier

  Remediation strategy:
    - Aggressive moisture control while mold is present.
    - Trigger a fixed dehumidifier cycle when RH ≥ 50%.
    - Each cycle runs for a hard 123 minutes; never stop early.
    - After each run, enforce a cooldown to avoid short-cycling the compressor.

  Notes:
    - Comfort band for people is typically 45–55% RH; for remediation we bias lower.
    - With this program, repeated cycles will occur if RH stays high after cooldown.
    - Adjust thresholds/cooldown as your hardware and climate demand.

  Wiring (typical):
    - DHT22 VCC -> 5V
    - DHT22 GND -> GND
    - DHT22 DATA -> D2 (use a 10k pull-up to 5V if your DHT board lacks it)
    - Relay VCC -> 5V
    - Relay GND -> GND
    - Relay IN  -> D7
    - Builtin LED mirrors relay state

  Libraries (install via Library Manager):
    - "DHT sensor library" by Adafruit
*/

#include <DHT.h>

// ----------------------- Configuration -----------------------
static const uint8_t DHT_PIN = 2;
static const uint8_t RELAY_PIN = 7;

// Set true if your relay is active-HIGH; many hobby boards are active-LOW.
static const bool RELAY_ACTIVE_HIGH = false;

// Remediation thresholds:
//   - Start a cycle at or above this RH.
//   - Choose 50% to be assertive while staying in a human-comfortable band.
static const float HUMIDITY_ON_PERCENT = 50.0f;

// Fixed run duration: 123 minutes (never interrupted once started).
static const unsigned long RUN_DURATION_MS = 123UL * 60UL * 1000UL;

// Cooldown after each run to protect the compressor from short cycling.
// Increase if your dehumidifier manufacturer recommends longer rest.
static const unsigned long COOLDOWN_MS = 20UL * 60UL * 1000UL; // 20 minutes

// DHT22 sampling; spec says ~0.5 Hz max; use 3 seconds for reliability.
static const unsigned long SAMPLE_PERIOD_MS = 3000UL;

// Exponential smoothing factor for humidity (0..1]. Higher = more responsive, lower = smoother.
static const float SMOOTHING_ALPHA = 0.25f;

// Optional: periodic status print to Serial (set to 0 to disable).
static const unsigned long STATUS_EVERY_MS = 30000UL;
// -------------------------------------------------------------

#define DHTTYPE DHT22
DHT dht(DHT_PIN, DHTTYPE);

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

void setup() {
	pinMode(RELAY_PIN, OUTPUT);
	pinMode(LED_BUILTIN, OUTPUT);
	setRelay(false);

	Serial.begin(115200);
	Serial.println(F("\nMoldBeGone — Remediation Dehumidifier Controller"));
	Serial.println(F("Initializing DHT22..."));
	dht.begin();
	Serial.println(F("Ready."));
}

void loop() {
	const unsigned long nowMs = millis();

	// Sample humidity on schedule
	if (nowMs - lastSampleMs >= SAMPLE_PERIOD_MS) {
		lastSampleMs = nowMs;

		const float h = dht.readHumidity();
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
	}

	// State machine
	switch (controllerState) {
		case ControllerState::IDLE: {
			// Start a cycle if filtered humidity is valid and at/above remediation trigger.
			if (!isnan(humidityFiltered) && humidityFiltered >= HUMIDITY_ON_PERCENT) {
				startRun(nowMs);
			}
			break;
		}

		case ControllerState::RUNNING: {
			// Enforce full, uninterruptible runtime.
			if (nowMs - runStartMs >= RUN_DURATION_MS) {
				endRunAndCooldown(nowMs);
			}
			break;
		}

		case ControllerState::COOLDOWN: {
			// Enforce compressor rest before another cycle can begin.
			if (nowMs - cooldownStartMs >= COOLDOWN_MS) {
				controllerState = ControllerState::IDLE;
				Serial.println(F("[COOLDOWN] Complete — back to IDLE."));
			}
			break;
		}
	}

	maybePrintStatus(nowMs);
}


