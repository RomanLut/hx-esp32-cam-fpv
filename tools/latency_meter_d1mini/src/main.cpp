// Glass-to-glass latency meter for WeMos D1 mini (ESP8266).
//
// A white LED in front of the air unit camera is switched on, and an SFH 5711
// ambient light sensor attached to the ground station screen detects when the
// LED image appears. The time between the LED switching and the sensor reaching
// the threshold is the glass-to-glass latency. The switch-off edge is measured
// the same way.
//
// Wiring and usage: /doc/latency_meter.md

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <algorithm>

// White LED anode through 33R resistor, cathode to GND. GPIO5 has no boot strapping function.
static const uint8_t PIN_LED = D1;
// On-board blue LED (GPIO2, active low) mirrors the measurement LED for wiring checks.
static const uint8_t PIN_STATUS_LED = LED_BUILTIN;
// SFH 5711 output with load resistor. D1 mini has a 220k/100k divider: 0..~3.2 V -> 0..1023.
static const uint8_t PIN_SENSOR = A0;

// Minimal gap in ADC counts between the highest dark sample and the lowest bright PWM peak.
// Phone OLEDs dim with PWM (240 Hz on a Samsung S20 FE), and the fast SFH 5711 follows it,
// so every level has a large ripple (~100-170 counts peak-to-peak). With a non-black dark
// image (camera auto exposure lifts it, seen at 50 fps), the dark peaks can be higher than
// the bright troughs, so single samples overlap. The levels are therefore compared by their
// per-PWM-period peaks: the threshold lies between the highest dark sample and the lowest
// bright peak, a rising edge is the first sample above it, and a falling edge is the last
// sample above it once no sample has reached it for a whole PWM period.
static const int MIN_BAND_GAP = 20;
// Longer than the longest dark gap between light pulses of the screen: 4.17 ms for a
// 240 Hz OLED PWM, but the Oculus Go low-persistence LCD flashes its backlight once per
// 60 Hz refresh (~6 ms pulse every 16.7 ms), so the window must cover a whole refresh.
// 25 ms also covers 50 Hz strobing.
static const uint32_t PWM_WINDOW_US = 25000;

static const uint32_t EDGE_TIMEOUT_US = 1000000;
static const uint32_t SETTLE_MS = 1000;
// The bright level is calibrated at the time trials see it, not after a long settle: in
// OV5640 50 fps modes the camera auto exposure compensates the LED within ~150 ms after
// each switch (seen on an Oculus Quest 2: dark peaks 337 -> LED peaks 373 at ~40 ms, back
// to ~335 after 1 s), so a 1 s settle measured identical dark and bright levels.
static const uint32_t BRIGHT_CALIBRATION_DELAY_MS = 200;
static const uint32_t BRIGHT_CALIBRATION_SAMPLE_MS = 100;
static const uint32_t DARK_RANDOM_MIN_MS = 300;
static const uint32_t DARK_RANDOM_MAX_MS = 700;
static const uint32_t BRIGHT_RANDOM_MIN_MS = 150;
static const uint32_t BRIGHT_RANDOM_MAX_MS = 350;
static const uint32_t SUMMARY_EVERY_TRIALS = 25;
static const uint32_t CALIBRATION_RETRY_MS = 3000;

static const size_t MAX_SAMPLES = 1000;

// Raw trace: 2000 samples every 100 us = 200 ms after the LED switch.
static const uint32_t TRACE_PERIOD_US = 100;
static const size_t TRACE_SAMPLES = 2000;

//===================================================================================
//===================================================================================
// Collected latency values for one edge type, in microseconds.
struct EdgeStats
{
    uint32_t values[MAX_SAMPLES];
    size_t count;
};

//===================================================================================
//===================================================================================
// ADC levels measured with the LED off and on.
struct Calibration
{
    bool valid;
    int darkMax;
    int brightPeakMin;
    int threshold;
    int armLevel;
    uint32_t pollPeriodUs;
};

static EdgeStats s_riseStats;
static EdgeStats s_fallStats;
static uint32_t s_sortBuffer[MAX_SAMPLES];
static Calibration s_cal;
static uint32_t s_trial = 0;
static bool s_paused = false;
static bool s_monitor = false;
static bool s_manualLed = false;
static uint32_t s_nextCalibrationAttemptMs = 0;
static uint32_t s_traceRequests = 0;
static uint16_t s_trace[TRACE_SAMPLES];

//===================================================================================
//===================================================================================
// Switches the measurement LED and mirrors its state on the on-board LED.
static void setLed(bool on)
{
    digitalWrite(PIN_LED, on ? HIGH : LOW);
    digitalWrite(PIN_STATUS_LED, on ? LOW : HIGH);
}

//===================================================================================
//===================================================================================
// Reads the light sensor.
static int readSensor()
{
    return analogRead(PIN_SENSOR);
}

//===================================================================================
//===================================================================================
// Samples the sensor for the given time and returns average, minimum, maximum and the
// lowest per-PWM_WINDOW_US peak (the bottom of the PWM-ripple envelope).
static void sampleLevel(uint32_t durationMs, int& average, int& minValue, int& maxValue, int& peakMin)
{
    uint32_t sum = 0;
    uint32_t n = 0;
    minValue = 1023;
    maxValue = 0;
    peakMin = 1023;
    int windowMax = 0;
    uint32_t windowStartUs = micros();
    const uint32_t start = millis();
    while (millis() - start < durationMs)
    {
        const int v = readSensor();
        sum += v;
        n++;
        minValue = std::min(minValue, v);
        maxValue = std::max(maxValue, v);
        windowMax = std::max(windowMax, v);
        if (micros() - windowStartUs >= PWM_WINDOW_US)
        {
            peakMin = std::min(peakMin, windowMax);
            windowMax = 0;
            windowStartUs = micros();
        }
        if ((n & 0xff) == 0)
        {
            yield();
        }
    }
    average = n ? (int)(sum / n) : 0;
}

//===================================================================================
//===================================================================================
// Measures the average time of one analogRead(), which is the timing resolution.
static uint32_t measurePollPeriodUs()
{
    const uint32_t count = 1000;
    const uint32_t start = micros();
    for (uint32_t i = 0; i < count; i++)
    {
        readSensor();
    }
    return (micros() - start) / count;
}

//===================================================================================
//===================================================================================
// Measures dark and bright screen levels and places the detection threshold in the middle
// of the gap between the highest dark sample and the lowest bright PWM peak. Prints hints
// and returns false when they are too close to separate reliably.
static bool calibrate()
{
    Serial.println(F("Calibrating: LED off..."));
    setLed(false);
    delay(SETTLE_MS);
    int dark = 0;
    int darkMin = 0;
    int darkMax = 0;
    int darkPeakMin = 0;
    sampleLevel(300, dark, darkMin, darkMax, darkPeakMin);

    Serial.println(F("Calibrating: LED on..."));
    setLed(true);
    delay(BRIGHT_CALIBRATION_DELAY_MS);
    int bright = 0;
    int brightMin = 0;
    int brightMax = 0;
    int brightPeakMin = 0;
    sampleLevel(BRIGHT_CALIBRATION_SAMPLE_MS, bright, brightMin, brightMax, brightPeakMin);
    setLed(false);

    const int gap = brightPeakMin - darkMax;
    s_cal.darkMax = darkMax;
    s_cal.brightPeakMin = brightPeakMin;
    s_cal.threshold = darkMax + gap / 2;
    // The arm level is between the dark range and the threshold.
    s_cal.armLevel = darkMax + gap / 4;
    s_cal.pollPeriodUs = measurePollPeriodUs();

    Serial.printf("Dark %d (%d..%d), bright %d (%d..%d, peaks >= %d), gap %d, threshold %d, ADC poll %u us\n",
        dark, darkMin, darkMax, bright, brightMin, brightMax, brightPeakMin, gap, s_cal.threshold,
        (unsigned)s_cal.pollPeriodUs);

    if (gap < MIN_BAND_GAP)
    {
        Serial.println(F("Calibration FAILED: dark and bright levels overlap. Check that the LED fills the camera"));
        Serial.println(F("view, the video is live, and the sensor is pressed against the LED image."));
        s_cal.valid = false;
        return false;
    }

    s_cal.valid = true;
    Serial.println(F("Calibration OK."));
    return true;
}

//===================================================================================
//===================================================================================
// Waits until the screen changes state and returns the edge time in edgeUs.
// Rising: the first of two consecutive samples at or above the threshold (two samples
// reject single-sample noise spikes); this is the first bright PWM pulse.
// Falling: the last sample at or above the threshold, confirmed once no sample has reached
// the threshold for PWM_WINDOW_US; this is the last bright PWM pulse. Bright PWM troughs
// below the threshold therefore do not end the bright state.
// Raw traces on a phone OLED showed equal screen-level on and off delays. The logarithmic
// SFH 5711 output decays slowly at low light (~10 ms from a bright PWM trough to the dark
// level), which delayed the old "first sample below threshold" falling detection by 3-5 ms.
static bool waitForEdge(bool rising, uint32_t startUs, uint32_t& edgeUs)
{
    bool pending = false;
    uint32_t pendingUs = 0;
    uint32_t lastAboveUs = startUs;
    while (true)
    {
        const uint32_t now = micros();
        const int v = readSensor();
        const bool above = v >= s_cal.threshold;
        if (rising)
        {
            if (above)
            {
                if (pending)
                {
                    edgeUs = pendingUs;
                    return true;
                }
                pending = true;
                pendingUs = now;
            }
            else
            {
                pending = false;
            }
        }
        else
        {
            if (above)
            {
                lastAboveUs = now;
            }
            else if (now - lastAboveUs >= PWM_WINDOW_US)
            {
                edgeUs = lastAboveUs;
                return true;
            }
        }
        if (now - startUs > EDGE_TIMEOUT_US)
        {
            return false;
        }
    }
}

//===================================================================================
//===================================================================================
// Appends a value to the edge statistics; the oldest half is dropped when full.
static void addSample(EdgeStats& stats, uint32_t valueUs)
{
    if (stats.count == MAX_SAMPLES)
    {
        const size_t half = MAX_SAMPLES / 2;
        memmove(stats.values, stats.values + half, (MAX_SAMPLES - half) * sizeof(uint32_t));
        stats.count = MAX_SAMPLES - half;
    }
    stats.values[stats.count++] = valueUs;
}

//===================================================================================
//===================================================================================
// Prints min / median / mean / max / standard deviation of one edge type in ms.
static void printEdgeStats(const char* name, const EdgeStats& stats)
{
    if (stats.count == 0)
    {
        Serial.printf("%s: no samples\n", name);
        return;
    }

    memcpy(s_sortBuffer, stats.values, stats.count * sizeof(uint32_t));
    std::sort(s_sortBuffer, s_sortBuffer + stats.count);

    double sum = 0;
    for (size_t i = 0; i < stats.count; i++)
    {
        sum += s_sortBuffer[i];
    }
    const double mean = sum / stats.count;
    double var = 0;
    for (size_t i = 0; i < stats.count; i++)
    {
        const double d = s_sortBuffer[i] - mean;
        var += d * d;
    }
    const double stddev = sqrt(var / stats.count);

    const size_t mid = stats.count / 2;
    const double median = (stats.count & 1) ? s_sortBuffer[mid] : (s_sortBuffer[mid - 1] + (double)s_sortBuffer[mid]) / 2.0;

    Serial.printf("%s: n=%u  min %.2f  median %.2f  mean %.2f  max %.2f  stddev %.2f ms\n",
        name, (unsigned)stats.count,
        s_sortBuffer[0] / 1000.0, median / 1000.0, mean / 1000.0,
        s_sortBuffer[stats.count - 1] / 1000.0, stddev / 1000.0);
}

//===================================================================================
//===================================================================================
// Prints statistics for both edges.
static void printStats()
{
    Serial.println(F("---- statistics ----"));
    printEdgeStats("LED on  -> screen bright", s_riseStats);
    printEdgeStats("LED off -> screen dark  ", s_fallStats);
    Serial.println(F("--------------------"));
}

//===================================================================================
//===================================================================================
// Prints the list of serial commands.
static void printHelp()
{
    Serial.println(F("Commands: s - statistics, r - reset statistics, c - recalibrate,"));
    Serial.println(F("          p - pause/resume, m - ADC monitor on/off, l - toggle LED (when paused/monitor),"));
    Serial.println(F("          t - capture raw sensor trace of one on and one off edge, h - help"));
}

//===================================================================================
//===================================================================================
// Samples the sensor at a fixed period into s_trace, starting at startUs.
static void captureTrace(uint32_t startUs)
{
    for (size_t i = 0; i < TRACE_SAMPLES; i++)
    {
        const uint32_t target = startUs + i * TRACE_PERIOD_US;
        while ((int32_t)(micros() - target) < 0)
        {
        }
        s_trace[i] = (uint16_t)readSensor();
    }
}

//===================================================================================
//===================================================================================
// Prints s_trace as "TRACE <name> <period_us> <count>" followed by comma-separated values.
static void printTrace(const char* name)
{
    Serial.printf("TRACE %s %u %u\n", name, (unsigned)TRACE_PERIOD_US, (unsigned)TRACE_SAMPLES);
    for (size_t i = 0; i < TRACE_SAMPLES; i++)
    {
        Serial.print(s_trace[i]);
        Serial.print((i % 50 == 49 || i == TRACE_SAMPLES - 1) ? '\n' : ',');
    }
    Serial.println(F("TRACE END"));
}

//===================================================================================
//===================================================================================
// Records the raw sensor waveform after the LED is switched on and after it is
// switched off, so the shape of the screen transition can be analyzed offline.
static void runTraceTrial()
{
    setLed(false);
    delay(random(DARK_RANDOM_MIN_MS, DARK_RANDOM_MAX_MS + 1));

    uint32_t startUs = micros();
    setLed(true);
    captureTrace(startUs);
    printTrace("on");

    delay(random(BRIGHT_RANDOM_MIN_MS, BRIGHT_RANDOM_MAX_MS + 1));

    startUs = micros();
    setLed(false);
    captureTrace(startUs);
    printTrace("off");
}

//===================================================================================
//===================================================================================
// Executes single-character commands received over the serial port.
static void handleSerial()
{
    while (Serial.available())
    {
        const char c = (char)Serial.read();
        switch (c)
        {
        case 's':
            printStats();
            break;
        case 'r':
            s_riseStats.count = 0;
            s_fallStats.count = 0;
            s_trial = 0;
            Serial.println(F("Statistics reset."));
            break;
        case 'c':
            s_cal.valid = false;
            s_nextCalibrationAttemptMs = 0;
            break;
        case 'p':
            s_paused = !s_paused;
            s_manualLed = false;
            setLed(false);
            Serial.println(s_paused ? F("Paused.") : F("Resumed."));
            break;
        case 'm':
            s_monitor = !s_monitor;
            s_manualLed = false;
            setLed(false);
            Serial.println(s_monitor ? F("ADC monitor on (measurement paused).") : F("ADC monitor off."));
            break;
        case 'l':
            if (s_paused || s_monitor)
            {
                s_manualLed = !s_manualLed;
                setLed(s_manualLed);
                Serial.println(s_manualLed ? F("LED on.") : F("LED off."));
            }
            break;
        case 't':
            s_traceRequests++;
            break;
        case 'h':
        case '?':
            printHelp();
            break;
        default:
            break;
        }
    }
}

//===================================================================================
//===================================================================================
// Runs one trial: random dark period, LED on, wait for bright screen, random bright
// period, LED off, wait for dark screen. The random periods prevent locking to the
// camera and display frame rates, so the results cover all frame phases.
static void runTrial()
{
    // The screen must be dark before the LED is switched on, otherwise the rising
    // edge would be detected immediately.
    const uint32_t armStart = millis();
    while (readSensor() > s_cal.armLevel)
    {
        if (millis() - armStart > SETTLE_MS)
        {
            Serial.println(F("Screen did not return to dark level, recalibrating."));
            s_cal.valid = false;
            return;
        }
        delay(1);
    }

    delay(random(DARK_RANDOM_MIN_MS, DARK_RANDOM_MAX_MS + 1));

    uint32_t edgeUs = 0;
    uint32_t startUs = micros();
    setLed(true);
    if (!waitForEdge(true, startUs, edgeUs))
    {
        setLed(false);
        Serial.println(F("Timeout waiting for bright screen, recalibrating."));
        s_cal.valid = false;
        return;
    }
    const uint32_t riseUs = edgeUs - startUs;

    delay(random(BRIGHT_RANDOM_MIN_MS, BRIGHT_RANDOM_MAX_MS + 1));

    startUs = micros();
    setLed(false);
    if (!waitForEdge(false, startUs, edgeUs))
    {
        Serial.println(F("Timeout waiting for dark screen, recalibrating."));
        s_cal.valid = false;
        return;
    }
    const uint32_t fallUs = edgeUs - startUs;

    addSample(s_riseStats, riseUs);
    addSample(s_fallStats, fallUs);
    s_trial++;

    Serial.printf("#%u  on->bright %.2f ms  off->dark %.2f ms\n",
        (unsigned)s_trial, riseUs / 1000.0, fallUs / 1000.0);

    if (s_trial % SUMMARY_EVERY_TRIALS == 0)
    {
        printStats();
    }
}

//===================================================================================
//===================================================================================
// Initializes pins and serial port, and switches WiFi off.
void setup()
{
    pinMode(PIN_LED, OUTPUT);
    pinMode(PIN_STATUS_LED, OUTPUT);
    setLed(false);

    // WiFi must be off: ESP8266 analogRead() conflicts with an active radio, and a
    // 2.4 GHz transmitter next to the FPV link would affect the latency being measured.
    WiFi.persistent(false);
    WiFi.mode(WIFI_OFF);
    WiFi.forceSleepBegin();
    delay(1);

    Serial.begin(115200);
    delay(200);
    randomSeed(RANDOM_REG32);

    Serial.println();
    Serial.println(F("Glass-to-glass latency meter (D1 mini + SFH 5711)"));
    printHelp();

    s_cal.valid = false;
    s_riseStats.count = 0;
    s_fallStats.count = 0;
}

//===================================================================================
//===================================================================================
// Main loop: handles commands, ADC monitor mode, calibration and trials.
void loop()
{
    handleSerial();

    if (s_monitor)
    {
        Serial.printf("ADC %d  LED %s\n", readSensor(), s_manualLed ? "on" : "off");
        delay(100);
        return;
    }

    if (s_traceRequests > 0)
    {
        s_traceRequests--;
        runTraceTrial();
        return;
    }

    if (s_paused)
    {
        delay(10);
        return;
    }

    if (!s_cal.valid)
    {
        if ((int32_t)(millis() - s_nextCalibrationAttemptMs) < 0)
        {
            delay(10);
            return;
        }
        if (!calibrate())
        {
            s_nextCalibrationAttemptMs = millis() + CALIBRATION_RETRY_MS;
            return;
        }
    }

    runTrial();
}
