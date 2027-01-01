#pragma once
// Pure fan-control logic for Fan-Control.
//
// Nothing in this header touches Windows, WMI or the hardware, so it can be
// compiled and unit-tested with any C++17 compiler (see tests/test_fan_logic.cpp).
// main.cpp supplies the temperature readings and performs the actual writes.

namespace fan {

// ---------------------------------------------------------------------------
// Tunables
// ---------------------------------------------------------------------------
constexpr int TABLE_SIZE = 150;              // lookup index = temperature in C (0..149)
constexpr int MAX_TEMP = TABLE_SIZE - 1;
constexpr int MAX_CURVE_POINTS = 32;         // per section
constexpr int MAX_RAW_SPEED = 229;           // embedded-controller duty value for 100 %

// Slew limits: the most the fan percentage may change in one write (one write
// per 2-second cycle). Small steps keep the fan motor's current draw smooth.
constexpr int SLEW_UP_PERCENT = 10;          // normal increase per cycle
constexpr int SLEW_DOWN_PERCENT = 5;         // decrease per cycle
constexpr int SLEW_EMERGENCY_PERCENT = 25;   // increase per cycle when critical or sensor lost
constexpr int WAIT_RAMP_DOWN_CYCLES = 5;     // cycles a lower target must persist before slowing
constexpr int WRITE_DEADBAND_PERCENT = 3;    // target changes smaller than this do not start a ramp
constexpr int TEMP_AVERAGE_SAMPLES = 3;      // readings averaged before the curve lookup
constexpr int EMERGENCY_TEMP_THRESHOLD = 99; // at/above this: no averaging, emergency slew rate
constexpr int FULL_SPEED_TEMP = 99;          // at/above this, 100 % regardless of the config
constexpr int HYSTERESIS_C = 3;              // temperature must fall this far before fans slow
constexpr int SENSOR_GRACE_CYCLES = 5;       // failed reads tolerated before the fail-safe

// Battery charge limit accepted in the config, in percent.
constexpr int NO_CHARGE_LIMIT = -1;          // not configured: leave the battery alone
constexpr int MIN_CHARGE_LIMIT = 0;
constexpr int MAX_CHARGE_LIMIT = 100;        // 100 = no limit (standard charging)

struct CurvePoint {
    int temp;
    int speed;
};

struct CurveTables {
    int cpu[TABLE_SIZE];
    int gpu[TABLE_SIZE];
};

constexpr CurvePoint DEFAULT_CPU_CURVE[] = { {40, 30}, {50, 45}, {60, 65}, {70, 85}, {80, 100} };
constexpr CurvePoint DEFAULT_GPU_CURVE[] = { {40, 30}, {50, 45}, {60, 70}, {75, 90}, {85, 100} };
constexpr int DEFAULT_CPU_CURVE_COUNT = sizeof(DEFAULT_CPU_CURVE) / sizeof(DEFAULT_CPU_CURVE[0]);
constexpr int DEFAULT_GPU_CURVE_COUNT = sizeof(DEFAULT_GPU_CURVE) / sizeof(DEFAULT_GPU_CURVE[0]);

inline int Clamp(int value, int low, int high) {
    return value < low ? low : (value > high ? high : value);
}

// Percent (0..100) -> raw duty (0..229), rounding up.
inline int PercentToSpeed(int percent) {
    if (percent <= 0) return 0;
    if (percent >= 100) return MAX_RAW_SPEED;
    return (percent * MAX_RAW_SPEED + 99) / 100;
}

// ---------------------------------------------------------------------------
// Curve -> lookup table
// ---------------------------------------------------------------------------

// Builds a 0..149 C lookup table from curve points (piecewise linear).
// Two safety rules are applied on top of the user's points:
//   * the table never decreases as temperature rises;
//   * from FULL_SPEED_TEMP upwards it is always 100 %.
// Returns true if the user's points had to be adjusted for the first rule.
// count must be >= 1; points beyond MAX_CURVE_POINTS are ignored.
inline bool BuildCurveTable(const CurvePoint* points, int count, int* table) {
    if (count > MAX_CURVE_POINTS) count = MAX_CURVE_POINTS;
    if (count <= 0) {
        for (int t = 0; t < TABLE_SIZE; t++) table[t] = 100;
        return false;
    }

    // Insertion sort by temperature ascending.
    CurvePoint sorted[MAX_CURVE_POINTS];
    for (int i = 0; i < count; i++) {
        sorted[i].temp = Clamp(points[i].temp, 0, MAX_TEMP);
        sorted[i].speed = Clamp(points[i].speed, 0, 100);
    }
    for (int i = 1; i < count; i++) {
        CurvePoint key = sorted[i];
        int j = i - 1;
        while (j >= 0 && sorted[j].temp > key.temp) {
            sorted[j + 1] = sorted[j];
            j--;
        }
        sorted[j + 1] = key;
    }

    // Below the first point: hold its speed.
    for (int t = 0; t < sorted[0].temp; t++) table[t] = sorted[0].speed;

    // Between points: linear interpolation with rounding.
    for (int i = 0; i < count - 1; i++) {
        const int t0 = sorted[i].temp, t1 = sorted[i + 1].temp;
        const int s0 = sorted[i].speed, s1 = sorted[i + 1].speed;
        const int rangeT = t1 - t0, rangeS = s1 - s0;

        for (int t = t0; t <= t1; t++) {
            if (rangeT > 0) {
                const int num = rangeS * (t - t0);
                const int roundOffset = (num >= 0) ? (rangeT / 2) : -(rangeT / 2);
                table[t] = Clamp(s0 + (num + roundOffset) / rangeT, 0, 100);
            }
            else {
                table[t] = s1;
            }
        }
    }

    // From the last point upwards: hold its speed.
    for (int t = sorted[count - 1].temp; t < TABLE_SIZE; t++) table[t] = sorted[count - 1].speed;

    // Safety rule 1: never slow down as it gets hotter.
    bool adjusted = false;
    for (int t = 1; t < TABLE_SIZE; t++) {
        if (table[t] < table[t - 1]) {
            table[t] = table[t - 1];
            adjusted = true;
        }
    }

    // Safety rule 2: full speed in critical territory.
    for (int t = FULL_SPEED_TEMP; t < TABLE_SIZE; t++) table[t] = 100;

    return adjusted;
}

inline void BuildDefaultTables(CurveTables& tables) {
    BuildCurveTable(DEFAULT_CPU_CURVE, DEFAULT_CPU_CURVE_COUNT, tables.cpu);
    BuildCurveTable(DEFAULT_GPU_CURVE, DEFAULT_GPU_CURVE_COUNT, tables.gpu);
}

// ---------------------------------------------------------------------------
// Config parser
// ---------------------------------------------------------------------------
//
//   # comment (also ';'), allowed on its own line or after a value
//   [CPU]            section header, case-insensitive, spaces allowed inside
//   40:30            <temperature C>:<fan %>, spaces/tabs allowed around ':'
//   [BATTERY]        optional section
//   limit = 60       battery charge limit in % ('=' or ':', optional '%' at the end)
//   shutdown_limit = 80   limit while the laptop is off, asleep or hibernating
//   enabled = no     switches both limits off (yes/no, on/off, true/false, 1/0)
//
// A line that is not understood is rejected as a whole (never half-applied).

struct ParseResult {
    CurvePoint cpu[MAX_CURVE_POINTS];
    int cpuCount = 0;
    CurvePoint gpu[MAX_CURVE_POINTS];
    int gpuCount = 0;
    int chargeLimit = NO_CHARGE_LIMIT; // battery charge limit in %
    int shutdownChargeLimit = NO_CHARGE_LIMIT; // the same while shut down, asleep or hibernating
    bool chargeLimitEnabled = true; // false = charge normally, whatever the two limits say
    bool badChargeLimit = false; // a line in [BATTERY] was rejected
    int badLines = 0;          // lines that were rejected
    int firstBadLine = 0;      // 1-based line number of the first rejected line
    bool wrongEncoding = false; // UTF-16 / binary data: nothing was parsed
};

namespace detail {

inline bool IsBlank(char c) { return c == ' ' || c == '\t'; }
inline bool IsDigit(char c) { return c >= '0' && c <= '9'; }
inline char Upper(char c) { return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c; }

// Parses 1..4 decimal digits. Returns false if there are none or too many.
inline bool ParseNumber(const char*& p, const char* end, int& value) {
    int digits = 0;
    value = 0;
    while (p < end && IsDigit(*p)) {
        if (++digits > 4) return false;
        value = value * 10 + (*p - '0');
        p++;
    }
    return digits > 0;
}

inline void SkipBlanks(const char*& p, const char* end) {
    while (p < end && IsBlank(*p)) p++;
}

// Compares [start, end) with an upper-case word, ignoring case.
inline bool EqualsWord(const char* start, const char* end, const char* upperWord) {
    while (start < end && *upperWord && Upper(*start) == *upperWord) {
        start++;
        upperWord++;
    }
    return start == end && *upperWord == '\0';
}

// True if only blanks or a comment remain on the line.
inline bool RestIsEmpty(const char* p, const char* end) {
    SkipBlanks(p, end);
    return p == end || *p == '#' || *p == ';';
}

// Parses the value of "enabled": yes/no, on/off, true/false or 1/0.
inline bool ParseSwitch(const char* p, const char* end, bool& on) {
    const char* start = p;
    while (p < end && !IsBlank(*p) && *p != '#' && *p != ';') p++;
    if (!RestIsEmpty(p, end)) return false;

    if (EqualsWord(start, p, "YES") || EqualsWord(start, p, "ON") ||
        EqualsWord(start, p, "TRUE") || EqualsWord(start, p, "1")) {
        on = true;
        return true;
    }
    if (EqualsWord(start, p, "NO") || EqualsWord(start, p, "OFF") ||
        EqualsWord(start, p, "FALSE") || EqualsWord(start, p, "0")) {
        on = false;
        return true;
    }
    return false;
}

// Parses one line of [BATTERY]: "limit = 60", "shutdown_limit = 80" (also ':'
// and a trailing '%') or "enabled = no".
inline bool ParseBatteryLine(const char* p, const char* end, ParseResult& out) {
    const char* nameStart = p;
    while (p < end && !IsBlank(*p) && *p != '=' && *p != ':') p++;
    const char* nameEnd = p;

    SkipBlanks(p, end);
    if (p == end || (*p != '=' && *p != ':')) return false;
    p++;
    SkipBlanks(p, end);

    if (EqualsWord(nameStart, nameEnd, "ENABLED")) return ParseSwitch(p, end, out.chargeLimitEnabled);

    int* limit = nullptr;
    if (EqualsWord(nameStart, nameEnd, "LIMIT")) limit = &out.chargeLimit;
    else if (EqualsWord(nameStart, nameEnd, "SHUTDOWN_LIMIT")) limit = &out.shutdownChargeLimit;
    else return false;

    int value = 0;
    if (!ParseNumber(p, end, value)) return false;
    SkipBlanks(p, end);
    if (p < end && *p == '%') p++;
    if (!RestIsEmpty(p, end)) return false;
    if (value < MIN_CHARGE_LIMIT || value > MAX_CHARGE_LIMIT) return false;

    *limit = value;
    return true;
}

} // namespace detail

inline void ParseConfig(const char* data, int length, ParseResult& out) {
    out = ParseResult{};
    if (!data || length <= 0) return;

    const unsigned char* u = reinterpret_cast<const unsigned char*>(data);

    // UTF-16 (either byte order) or anything with embedded NULs is not a text
    // config we can read; refuse it rather than half-parse it.
    if (length >= 2 && ((u[0] == 0xFF && u[1] == 0xFE) || (u[0] == 0xFE && u[1] == 0xFF))) {
        out.wrongEncoding = true;
        return;
    }
    for (int i = 0; i < length; i++) {
        if (u[i] == 0) {
            out.wrongEncoding = true;
            return;
        }
    }

    const char* p = data;
    const char* const fileEnd = data + length;

    // Skip a UTF-8 byte-order mark.
    if (length >= 3 && u[0] == 0xEF && u[1] == 0xBB && u[2] == 0xBF) p += 3;

    int section = 0; // 0 = none/unknown, 1 = CPU, 2 = GPU, 3 = BATTERY
    int lineNo = 0;

    while (p < fileEnd) {
        // Isolate one line: [p, end)
        const char* end = p;
        while (end < fileEnd && *end != '\n') end++;
        const char* next = (end < fileEnd) ? end + 1 : end;
        if (end > p && end[-1] == '\r') end--;
        lineNo++;

        bool bad = false;
        detail::SkipBlanks(p, end);

        if (p == end || *p == '#' || *p == ';') {
            // blank line or comment
        }
        else if (*p == '[') {
            p++;
            detail::SkipBlanks(p, end);
            const char* nameStart = p;
            while (p < end && *p != ']' && !detail::IsBlank(*p)) p++;
            const char* nameEnd = p;
            detail::SkipBlanks(p, end);

            section = 0;
            if (p < end && *p == ']' && detail::RestIsEmpty(p + 1, end)) {
                if (detail::EqualsWord(nameStart, nameEnd, "CPU")) section = 1;
                else if (detail::EqualsWord(nameStart, nameEnd, "GPU")) section = 2;
                else if (detail::EqualsWord(nameStart, nameEnd, "BATTERY")) section = 3;
            }
            if (section == 0) bad = true;
        }
        else if (section == 3) {
            if (!detail::ParseBatteryLine(p, end, out)) {
                bad = true;
                out.badChargeLimit = true;
            }
        }
        else {
            int temp = 0, speed = 0;
            bool ok = detail::ParseNumber(p, end, temp);
            if (ok) {
                detail::SkipBlanks(p, end);
                ok = (p < end && *p == ':');
            }
            if (ok) {
                p++;
                detail::SkipBlanks(p, end);
                ok = detail::ParseNumber(p, end, speed);
            }
            if (ok) ok = detail::RestIsEmpty(p, end);
            if (ok) ok = (temp >= 0 && temp <= MAX_TEMP);

            if (!ok) {
                bad = true;
            }
            else {
                if (speed > 100) speed = 100;
                if (section == 1 && out.cpuCount < MAX_CURVE_POINTS) {
                    out.cpu[out.cpuCount++] = { temp, speed };
                }
                else if (section == 2 && out.gpuCount < MAX_CURVE_POINTS) {
                    out.gpu[out.gpuCount++] = { temp, speed };
                }
                else {
                    bad = true; // outside any known section, or section full
                }
            }
        }

        if (bad) {
            if (out.badLines == 0) out.firstBadLine = lineNo;
            out.badLines++;
        }
        p = next;
    }
}

enum ConfigFlags : unsigned {
    CFG_OK = 0,
    CFG_WRONG_ENCODING = 1u << 0, // file rejected; both curves are the defaults
    CFG_CPU_DEFAULTED = 1u << 1,  // no usable [CPU] points; default CPU curve used
    CFG_GPU_DEFAULTED = 1u << 2,  // no usable [GPU] points; default GPU curve used
    CFG_BAD_LINES = 1u << 3,      // some lines were rejected (see ParseResult)
    CFG_CPU_ADJUSTED = 1u << 4,   // CPU curve decreased somewhere and was flattened
    CFG_GPU_ADJUSTED = 1u << 5,   // GPU curve decreased somewhere and was flattened
};

// Turns config text into lookup tables. A section with no usable points gets
// the built-in default curve, never a flat or zero table.
inline unsigned BuildTablesFromConfig(const char* data, int length, CurveTables& tables, ParseResult& parsed) {
    ParseConfig(data, length, parsed);

    unsigned flags = CFG_OK;
    if (parsed.wrongEncoding) flags |= CFG_WRONG_ENCODING;
    if (parsed.badLines > 0) flags |= CFG_BAD_LINES;

    if (parsed.cpuCount > 0) {
        if (BuildCurveTable(parsed.cpu, parsed.cpuCount, tables.cpu)) flags |= CFG_CPU_ADJUSTED;
    }
    else {
        BuildCurveTable(DEFAULT_CPU_CURVE, DEFAULT_CPU_CURVE_COUNT, tables.cpu);
        flags |= CFG_CPU_DEFAULTED;
    }

    if (parsed.gpuCount > 0) {
        if (BuildCurveTable(parsed.gpu, parsed.gpuCount, tables.gpu)) flags |= CFG_GPU_ADJUSTED;
    }
    else {
        BuildCurveTable(DEFAULT_GPU_CURVE, DEFAULT_GPU_CURVE_COUNT, tables.gpu);
        flags |= CFG_GPU_DEFAULTED;
    }

    return flags;
}

// ---------------------------------------------------------------------------
// Battery charge limit
// ---------------------------------------------------------------------------

constexpr int CHARGE_POLICY_STANDARD = 0;    // charge to 100 %
constexpr int CHARGE_POLICY_CUSTOM = 4;      // stop at the configured level

inline int ChargePolicyFor(int limit) {
    return limit < MAX_CHARGE_LIMIT ? CHARGE_POLICY_CUSTOM : CHARGE_POLICY_STANDARD;
}

// The limits to use, once "enabled" has been taken into account.
struct ChargeLimits {
    int running = NO_CHARGE_LIMIT;  // while the laptop is on
    int away = NO_CHARGE_LIMIT;     // while it is shut down, asleep or hibernating
};

// Switched off means "charge normally", which has to be sent: the laptop
// remembers an earlier limit, even across a shutdown.
inline ChargeLimits ChargeLimitsFrom(const ParseResult& parsed) {
    ChargeLimits limits;
    limits.running = parsed.chargeLimitEnabled ? parsed.chargeLimit : MAX_CHARGE_LIMIT;
    limits.away = parsed.chargeLimitEnabled ? parsed.shutdownChargeLimit : NO_CHARGE_LIMIT;
    return limits;
}

// The limit that should be in force now. Without a separate limit for "away"
// the normal one simply stays.
inline int ChargeLimitFor(const ChargeLimits& limits, bool away) {
    return (away && limits.away != NO_CHARGE_LIMIT) ? limits.away : limits.running;
}

// Do the values read back from the embedded controller match the limit? Only
// the "custom" bit of the policy counts, and the stop level only matters while
// that bit is set.
inline bool ChargeLimitMatches(int limit, int policy, int stop) {
    const bool custom = (policy & CHARGE_POLICY_CUSTOM) != 0;
    if (ChargePolicyFor(limit) == CHARGE_POLICY_STANDARD) return !custom;
    return custom && stop == limit;
}

// When to send the limit: at once when requested, then after 1, 2, 4 ... cycles
// for as long as it fails (about a minute in total), and from then on every 5
// minutes. Once it worked there is nothing left to do. It never gives up: the
// laptop could otherwise stay on shutdown_limit while it is in use.
constexpr int CHARGE_FAST_ATTEMPTS = 6;
constexpr int CHARGE_SLOW_RETRY_CYCLES = 150;

struct ChargeSchedule {
    bool pending = false;     // false = nothing to do
    int failures = 0;         // failed tries since the request
    int waitCycles = 0;       // cycles to skip before the next try
};

inline void RequestCharge(ChargeSchedule& s, int limit) {
    s = ChargeSchedule{}; // also drops a request that was still being retried
    s.pending = (limit != NO_CHARGE_LIMIT);
}

// Called once per cycle: true if the limit should be sent now.
inline bool ChargeAttemptDue(ChargeSchedule& s) {
    if (!s.pending) return false;
    if (s.waitCycles > 0) {
        s.waitCycles--;
        return false;
    }
    return true;
}

inline void ChargeAttemptDone(ChargeSchedule& s, bool succeeded) {
    if (succeeded) {
        s = ChargeSchedule{};
        return;
    }
    if (s.failures < CHARGE_FAST_ATTEMPTS) s.failures++;
    const int cycles = (s.failures < CHARGE_FAST_ATTEMPTS) ? (1 << (s.failures - 1)) : CHARGE_SLOW_RETRY_CYCLES;
    s.waitCycles = cycles - 1;
}

// ---------------------------------------------------------------------------
// Sensor handling
// ---------------------------------------------------------------------------

struct SensorState {
    int lastGood = -1;
    int failCount = 0;
};

// Feeds one reading into the tracker. Returns the temperature to act on, or -1
// when the sensor has been unreadable for longer than the grace period (or has
// never been read) and the caller must go to the fail-safe.
inline int TrackSensor(SensorState& state, bool readOk, int value) {
    if (readOk) {
        state.lastGood = Clamp(value, 0, MAX_TEMP);
        state.failCount = 0;
        return state.lastGood;
    }
    if (state.failCount < 1000000) state.failCount++;
    if (state.lastGood >= 0 && state.failCount <= SENSOR_GRACE_CYCLES) return state.lastGood;
    return -1;
}

// Temperature hysteresis: follows rises immediately, but only follows a fall
// once the temperature is more than HYSTERESIS_C below the held value. Stops
// the fan hunting when the temperature wobbles around a curve step.
struct TempFilter {
    int held = -1;
};

inline int ApplyHysteresis(TempFilter& filter, int temp) {
    if (filter.held < 0 || temp > filter.held) {
        filter.held = temp;
    }
    else if (temp < filter.held - HYSTERESIS_C) {
        filter.held = temp + HYSTERESIS_C;
    }
    return filter.held;
}

// Moving average of the last TEMP_AVERAGE_SAMPLES readings. It does not hide a
// single hot sample completely, but it limits what one can do: the fan takes a
// step or two instead of heading for the speed that one reading would call for.
struct TempAverage {
    int samples[TEMP_AVERAGE_SAMPLES] = {};
    int count = 0;
    int next = 0;
};

inline void ResetAverage(TempAverage& average) {
    average.count = 0;
    average.next = 0;
}

// Rounded mean of the stored readings, or `fallback` if there are none yet.
inline int MeanOf(const TempAverage& average, int fallback) {
    if (average.count <= 0) return fallback;
    int sum = 0;
    for (int i = 0; i < average.count; i++) sum += average.samples[i];
    return (sum + average.count / 2) / average.count;
}

// Adds a reading and returns the rounded mean of the stored readings.
inline int PushSample(TempAverage& average, int temp) {
    average.samples[average.next] = temp;
    average.next = (average.next + 1) % TEMP_AVERAGE_SAMPLES;
    if (average.count < TEMP_AVERAGE_SAMPLES) average.count++;
    return MeanOf(average, temp);
}

// ---------------------------------------------------------------------------
// Ramp logic (slew-rate limited)
// ---------------------------------------------------------------------------

struct FanState {
    int appliedPercent = -1;  // -1 = nothing written yet
    int downHoldCycles = 0;   // consecutive cycles the target has been below the applied value
    bool ramping = false;     // a ramp is under way and runs until the target is reached
    bool forceWrite = false;  // re-send a value even if unchanged (after resume / reconnect)
};

// Decides what to write this cycle. Returns the percentage to send to the
// hardware, or -1 for "nothing to write". No single write moves the fan by
// more than the slew limits above. The applied value is only updated by
// CommitFanPercent, which the caller invokes after the write succeeded; a
// failed write is therefore retried on the next cycle.
//
// startPercent is where to begin when nothing has been written yet (the low
// end of the curve), so that even the first write is not a large jump upward.
inline int NextFanPercent(FanState& state, int targetPercent, int currentTemp, int startPercent) {
    if (state.appliedPercent < 0) {
        return targetPercent < startPercent ? targetPercent : startPercent;
    }

    int next = state.appliedPercent;
    int gap = targetPercent - state.appliedPercent;
    if (gap < 0) gap = -gap;
    if (gap == 0) state.ramping = false;

    // Deadband: a target that is only a point or two away does not start a
    // ramp (fewer writes to the embedded controller). It never holds the fan
    // short of full speed, never applies when critical, and a ramp that has
    // started always runs on to its target.
    const bool urgent = (currentTemp >= EMERGENCY_TEMP_THRESHOLD) || (targetPercent >= 100);
    const bool ignore = !state.ramping && !urgent && gap < WRITE_DEADBAND_PERCENT;

    if (gap == 0 || ignore) {
        state.downHoldCycles = 0;
    }
    else if (targetPercent > state.appliedPercent) {
        state.downHoldCycles = 0;
        const int step = (currentTemp >= EMERGENCY_TEMP_THRESHOLD) ? SLEW_EMERGENCY_PERCENT : SLEW_UP_PERCENT;
        next = state.appliedPercent + step;
        if (next > targetPercent) next = targetPercent;
    }
    else {
        // Slowing down is never urgent: the lower target has to persist first.
        if (state.downHoldCycles < WAIT_RAMP_DOWN_CYCLES) state.downHoldCycles++;
        if (state.downHoldCycles >= WAIT_RAMP_DOWN_CYCLES) {
            next = state.appliedPercent - SLEW_DOWN_PERCENT;
            if (next < targetPercent) next = targetPercent;
        }
    }

    if (next != state.appliedPercent) state.ramping = true;

    if (next != state.appliedPercent || state.forceWrite) return next;
    return -1;
}

inline void CommitFanPercent(FanState& state, int percent) {
    state.appliedPercent = percent;
    state.forceWrite = false;
}

// Asks for the fan's value to be sent again on the next cycle even if it has
// not changed (the hardware may have forgotten it, e.g. across sleep). The
// ramp continues from the last applied value rather than starting over.
inline void RequestRewrite(FanState& state) {
    state.forceWrite = true;
}

// One fan's whole decision for a cycle: sensor reading -> percentage to write
// (or -1). temp < 0 means "sensor unusable": the fan heads for full speed at
// the emergency slew rate. freshReading is false on cycles where the sensor
// was not read and `temp` is the previous value again; such a repeat is not
// added to the average a second time.
inline int DecideFan(FanState& state, TempFilter& filter, TempAverage& average, const int* table, int temp,
    bool freshReading = true) {
    int actual, smoothed;
    if (temp < 0) {
        actual = MAX_TEMP;
        smoothed = MAX_TEMP;
        ResetAverage(average); // do not let the placeholder pollute later averages
    }
    else {
        actual = Clamp(temp, 0, MAX_TEMP);
        const int mean = freshReading ? PushSample(average, actual) : MeanOf(average, actual);
        // A critical reading is acted on as it is, not averaged down.
        smoothed = (actual >= EMERGENCY_TEMP_THRESHOLD) ? actual : mean;
    }
    const int held = ApplyHysteresis(filter, smoothed);
    return NextFanPercent(state, table[held], actual, table[0]);
}

// ---------------------------------------------------------------------------
// Alternating sensor reads
// ---------------------------------------------------------------------------
//
// To keep traffic to the embedded controller low and even, only one sensor is
// read per cycle: the CPU on even cycles, the GPU on odd ones. The fans are
// still evaluated every cycle, using the most recent value of each sensor.
// A sensor that has no usable value yet (first cycle, after resume) or whose
// last read failed is read on every cycle until it is healthy again.

struct ReadPlan {
    bool readCpu;
    bool readGpu;
};

inline ReadPlan PlanReads(unsigned cycle, bool cpuNeedsRead, bool gpuNeedsRead) {
    const bool cpuTurn = (cycle % 2u) == 0u;
    return { cpuTurn || cpuNeedsRead, !cpuTurn || gpuNeedsRead };
}

// ---------------------------------------------------------------------------
// Controller: one control cycle, without any I/O
// ---------------------------------------------------------------------------
//
// main.cpp does the reading and writing; everything that decides *what* to
// read and write lives here so that it can be tested.
//
//   plan   = PlanCycle(controller)                      which sensors to read
//   orders = RunCycle(controller, tables, plan, cpu, gpu)   what to send to each fan
//   CommitFanPercent(controller.cpuFan, orders.cpuPercent)  after a successful write

// One sensor reading as main.cpp obtained it. `ok` means the read succeeded
// AND returned a believable value; a temperature of 0 or below, or a result
// with no usable number in it, is not believable for either sensor.
struct SensorInput {
    bool ok;
    int value;
};

inline SensorInput MakeSensorInput(bool callSucceeded, bool hasNumber, int value) {
    return { callSucceeded && hasNumber && value > 0, value };
}

struct Controller {
    FanState cpuFan, gpuFan;
    TempFilter cpuFilter, gpuFilter;
    TempAverage cpuAverage, gpuAverage;
    SensorState cpuSensor, gpuSensor;

    unsigned cycle = 0;
    bool cpuNeedsRead = true;   // no value yet, or the last read failed
    bool gpuNeedsRead = true;

    int cpuTemp = -1;           // what the CPU fan acts on (-1 = sensor lost: fail-safe)
    int gpuSensorTemp = -1;     // the GPU sensor's own value (-1 = sensor lost)
    int gpuTemp = -1;           // what the GPU fan acts on
    bool gpuFollowsCpu = false; // GPU sensor lost: the GPU fan is driven from the CPU temperature
};

struct FanOrders {
    int cpuPercent; // percentage to write, or -1 for "nothing to write"
    int gpuPercent;
};

inline ReadPlan PlanCycle(const Controller& c) {
    return PlanReads(c.cycle, c.cpuNeedsRead, c.gpuNeedsRead);
}

// cpu / gpu are only looked at for the sensors the plan said to read.
inline FanOrders RunCycle(Controller& c, const CurveTables& tables, const ReadPlan& plan,
    SensorInput cpu, SensorInput gpu) {
    c.cycle++;

    if (plan.readCpu) {
        c.cpuTemp = TrackSensor(c.cpuSensor, cpu.ok, cpu.value);
        // A failing CPU sensor is read every cycle: its fail-safe is full
        // speed, so it should be noticed the moment it works again.
        c.cpuNeedsRead = !cpu.ok;
    }

    if (plan.readGpu) {
        c.gpuSensorTemp = TrackSensor(c.gpuSensor, gpu.ok, gpu.value);
        // A failing GPU sensor is read every cycle only during the grace
        // period. Once the fan has fallen back to the CPU temperature the
        // sensor goes back to its normal turn (it may simply not exist, or
        // report nothing while the GPU is powered down).
        c.gpuNeedsRead = !gpu.ok && c.gpuSensorTemp >= 0;
    }

    // No usable GPU sensor: drive the GPU fan from the CPU temperature (which
    // is itself -1, i.e. full speed, if the CPU sensor is lost too).
    const bool followsCpu = (c.gpuSensorTemp < 0);
    if (followsCpu != c.gpuFollowsCpu) {
        c.gpuFollowsCpu = followsCpu;
        ResetAverage(c.gpuAverage); // do not mix readings from two different sensors
    }
    c.gpuTemp = followsCpu ? c.cpuTemp : c.gpuSensorTemp;
    const bool gpuFresh = followsCpu ? plan.readCpu : plan.readGpu;

    FanOrders orders;
    orders.cpuPercent = DecideFan(c.cpuFan, c.cpuFilter, c.cpuAverage, tables.cpu, c.cpuTemp, plan.readCpu);
    orders.gpuPercent = DecideFan(c.gpuFan, c.gpuFilter, c.gpuAverage, tables.gpu, c.gpuTemp, gpuFresh);
    return orders;
}

// After resume or a reconnect: what we knew is stale and the hardware may have
// forgotten what we sent. Read both sensors next cycle and send both fan
// values again (the ramps carry on from the last applied values).
inline void RequestRefresh(Controller& c) {
    c.cpuNeedsRead = true;
    c.gpuNeedsRead = true;
    RequestRewrite(c.cpuFan);
    RequestRewrite(c.gpuFan);
}

} // namespace fan
