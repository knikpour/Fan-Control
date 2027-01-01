// Unit tests for fan_logic.h. No Windows dependencies.
//
//   MSVC (Developer Command Prompt):  cl /std:c++20 /EHsc /W4 tests\test_fan_logic.cpp && test_fan_logic.exe
//   GCC / Clang:                      g++ -std=c++20 -Wall -Wextra tests/test_fan_logic.cpp -o test_fan_logic && ./test_fan_logic
//
// Exit code 0 means every check passed.

#include <cstdio>
#include <cstring>
#include <string>

#include "../fan_logic.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) \
    do { \
        g_checks++; \
        if (!(cond)) { g_failures++; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

#define CHECK_EQ(actual, expected) \
    do { \
        g_checks++; \
        const long long a_ = (actual), e_ = (expected); \
        if (a_ != e_) { g_failures++; std::printf("FAIL %s:%d  %s == %lld, expected %lld\n", __FILE__, __LINE__, #actual, a_, e_); } \
    } while (0)

static const char* const SAMPLE =
    "# Aorus Fan Config\r\n[CPU]\r\n40:30\r\n50:45\r\n60:65\r\n70:85\r\n80:100\r\n\r\n"
    "[GPU]\r\n40:30\r\n50:45\r\n60:70\r\n75:90\r\n85:100\r\n";

struct Loaded {
    fan::CurveTables tables;
    fan::ParseResult parsed;
    unsigned flags;
};

static Loaded Load(const std::string& text) {
    Loaded l;
    l.flags = fan::BuildTablesFromConfig(text.data(), static_cast<int>(text.size()), l.tables, l.parsed);
    return l;
}

static bool SameAsDefault(const fan::CurveTables& t) {
    fan::CurveTables d;
    fan::BuildDefaultTables(d);
    return std::memcmp(&t, &d, sizeof(d)) == 0;
}

static std::string ReplaceAll(std::string s, const std::string& from, const std::string& to) {
    for (size_t pos = 0; (pos = s.find(from, pos)) != std::string::npos; pos += to.size()) s.replace(pos, from.size(), to);
    return s;
}

// ---------------------------------------------------------------------------

static void TestDefaultCurve() {
    fan::CurveTables t;
    fan::BuildDefaultTables(t);
    CHECK_EQ(t.cpu[0], 30);
    CHECK_EQ(t.cpu[30], 30);
    CHECK_EQ(t.cpu[45], 38);
    CHECK_EQ(t.cpu[60], 65);
    CHECK_EQ(t.cpu[78], 97);
    CHECK_EQ(t.cpu[90], 100);
    CHECK_EQ(t.cpu[149], 100);
    CHECK_EQ(t.gpu[60], 70);
    CHECK_EQ(t.gpu[120], 100);
}

static void TestSampleConfigMatchesDefault() {
    const Loaded l = Load(SAMPLE);
    CHECK_EQ(l.flags, fan::CFG_OK);
    CHECK_EQ(l.parsed.cpuCount, 5);
    CHECK_EQ(l.parsed.gpuCount, 5);
    CHECK(SameAsDefault(l.tables));
}

// Inputs that used to produce 0 % or a flat 30 % at every temperature.
static void TestUnusableInputFallsBackToDefault() {
    // Empty / null input.
    {
        fan::CurveTables t;
        fan::ParseResult p;
        const unsigned flags = fan::BuildTablesFromConfig("", 0, t, p);
        CHECK(flags & fan::CFG_CPU_DEFAULTED);
        CHECK(flags & fan::CFG_GPU_DEFAULTED);
        CHECK(SameAsDefault(t));
        fan::BuildTablesFromConfig(nullptr, 0, t, p);
        CHECK(SameAsDefault(t));
    }
    // UTF-16LE with BOM.
    {
        std::string utf16 = "\xFF\xFE";
        for (const char* c = SAMPLE; *c; c++) { utf16.push_back(*c); utf16.push_back('\0'); }
        const Loaded l = Load(utf16);
        CHECK(l.flags & fan::CFG_WRONG_ENCODING);
        CHECK(SameAsDefault(l.tables));
    }
    // UTF-16LE without BOM (embedded NULs).
    {
        std::string utf16;
        for (const char* c = SAMPLE; *c; c++) { utf16.push_back(*c); utf16.push_back('\0'); }
        const Loaded l = Load(utf16);
        CHECK(l.flags & fan::CFG_WRONG_ENCODING);
        CHECK(SameAsDefault(l.tables));
    }
    // Unknown section names only.
    {
        const Loaded l = Load("[FOO]\n40:30\n80:100\n");
        CHECK(l.flags & fan::CFG_CPU_DEFAULTED);
        CHECK(l.flags & fan::CFG_GPU_DEFAULTED);
        CHECK(l.flags & fan::CFG_BAD_LINES);
        CHECK_EQ(l.parsed.firstBadLine, 1);
        CHECK(SameAsDefault(l.tables));
    }
    // Only one section present: the other gets the default, not a flat table.
    {
        const Loaded l = Load("[CPU]\n40:20\n80:90\n");
        CHECK(!(l.flags & fan::CFG_CPU_DEFAULTED));
        CHECK(l.flags & fan::CFG_GPU_DEFAULTED);
        CHECK_EQ(l.tables.cpu[30], 20);
        CHECK_EQ(l.tables.gpu[60], 70);
    }
}

// Formatting variations that must now parse exactly like the sample.
static void TestTolerantFormatting() {
    const std::string sample = SAMPLE;

    // UTF-8 BOM directly before the first section header.
    {
        const Loaded l = Load("\xEF\xBB\xBF" + sample.substr(sample.find("[CPU]")));
        CHECK_EQ(l.flags, fan::CFG_OK);
        CHECK(SameAsDefault(l.tables));
    }
    // Lower-case and padded section headers.
    {
        const Loaded l = Load(ReplaceAll(ReplaceAll(sample, "[CPU]", "[cpu]"), "[GPU]", "[ Gpu ]  # video"));
        CHECK_EQ(l.flags, fan::CFG_OK);
        CHECK(SameAsDefault(l.tables));
    }
    // Tab-indented data lines.
    {
        std::string s = ReplaceAll(sample, "\r\n", "\r\n\t");
        const Loaded l = Load(s);
        CHECK_EQ(l.flags, fan::CFG_OK);
        CHECK(SameAsDefault(l.tables));
    }
    // Spaces around the colon, either side.
    {
        CHECK(SameAsDefault(Load(ReplaceAll(sample, ":", " : ")).tables));
        CHECK(SameAsDefault(Load(ReplaceAll(sample, ":", ": ")).tables));
        CHECK(SameAsDefault(Load(ReplaceAll(sample, ":", "\t:")).tables));
        CHECK_EQ(Load(ReplaceAll(sample, ":", ": ")).flags, fan::CFG_OK);
    }
    // LF-only line endings, no trailing newline, inline comments, ';' comments.
    {
        const Loaded l = Load("; note\n[CPU]\n40:30 # idle\n50:45\n60:65\n70:85\n80:100 ; max\n[GPU]\n40:30\n50:45\n60:70\n75:90\n85:100");
        CHECK_EQ(l.flags, fan::CFG_OK);
        CHECK(SameAsDefault(l.tables));
    }
}

// Malformed lines are rejected whole; they never become a 0 % point.
static void TestMalformedLinesRejected() {
    {
        const Loaded l = Load("[CPU]\n40:\n50:45\n80:100\n[GPU]\n40:30\n85:100\n");
        CHECK(l.flags & fan::CFG_BAD_LINES);
        CHECK_EQ(l.parsed.badLines, 1);
        CHECK_EQ(l.parsed.firstBadLine, 2);
        CHECK_EQ(l.parsed.cpuCount, 2);
        CHECK_EQ(l.tables.cpu[30], 45); // the "40:" line did not become 40:0
    }
    {
        const Loaded l = Load("[CPU]\n:30\n40;30\n40:30x\n40:3 0\nabc\n4294967336:100\n40:99999\n200:50\n60:50\n");
        CHECK_EQ(l.parsed.badLines, 8);
        CHECK_EQ(l.parsed.cpuCount, 1);
        CHECK_EQ(l.parsed.cpu[0].temp, 60);
    }
    // Speeds above 100 are clamped, not rejected.
    {
        const Loaded l = Load("[CPU]\n40:20\n70:250\n");
        CHECK_EQ(l.parsed.badLines, 0);
        CHECK_EQ(l.tables.cpu[70], 100);
    }
    // More than MAX_CURVE_POINTS points: the extra ones are reported, nothing overflows.
    {
        std::string s = "[CPU]\n";
        for (int i = 0; i < 40; i++) s += std::to_string(40 + i) + ":" + std::to_string(30 + i) + "\n";
        const Loaded l = Load(s);
        CHECK_EQ(l.parsed.cpuCount, fan::MAX_CURVE_POINTS);
        CHECK_EQ(l.parsed.badLines, 40 - fan::MAX_CURVE_POINTS);
    }
}

static int LimitOf(const std::string& batteryLines) {
    return Load(std::string(SAMPLE) + "[BATTERY]\r\n" + batteryLines).parsed.chargeLimit;
}

static void TestChargeLimitConfig() {
    // Not configured: nothing to set, and nothing reported as wrong.
    CHECK_EQ(Load(SAMPLE).parsed.chargeLimit, fan::NO_CHARGE_LIMIT);
    CHECK_EQ(LimitOf("#limit = 60\r\n"), fan::NO_CHARGE_LIMIT);

    const char* const good[] = { "limit = 60", "limit=60", "LIMIT : 60", "\tLimit = 60 %  # comment", "limit = 60%" };
    for (const char* text : good) {
        const Loaded l = Load(std::string(SAMPLE) + "[battery]\n" + text);
        CHECK_EQ(l.parsed.chargeLimit, 60);
        CHECK_EQ(l.flags, fan::CFG_OK);
        CHECK(!l.parsed.badChargeLimit);
        CHECK(SameAsDefault(l.tables)); // the curves are unaffected
    }
    CHECK_EQ(LimitOf("limit = 100"), 100);
    CHECK_EQ(LimitOf("limit = 59"), 59);
    CHECK_EQ(LimitOf("limit = 0"), 0); // a real limit, not "not configured"
    CHECK_EQ(LimitOf("limit = 60\nlimit = 80\n"), 80); // the last one counts

    const char* const bad[] = { "limit = 101", "limit = -1", "limit = -60", "limit = 60.5", "limit = 60 70",
        "limit = off", "limit =", "limit", "limit 60", "= 60", "limits = 60", "60", "60:80", "limit = 99999", "limit = 60%%" };
    for (const char* text : bad) {
        const Loaded l = Load(std::string(SAMPLE) + "[BATTERY]\n" + text);
        CHECK_EQ(l.parsed.chargeLimit, fan::NO_CHARGE_LIMIT);
        CHECK(l.parsed.badChargeLimit);
        CHECK_EQ(l.parsed.badLines, 1);
        CHECK(SameAsDefault(l.tables));
    }

    // Only valid inside [BATTERY], and curve points are not valid there.
    CHECK_EQ(Load("limit = 60\n" + std::string(SAMPLE)).parsed.chargeLimit, fan::NO_CHARGE_LIMIT);
    CHECK_EQ(Load(std::string(SAMPLE) + "limit = 60\n").parsed.chargeLimit, fan::NO_CHARGE_LIMIT);
    CHECK_EQ(Load("[BATTERY]\nlimit = 60\n" + std::string(SAMPLE)).parsed.cpuCount, 5);
}

static fan::ParseResult Battery(const std::string& lines) {
    return Load(std::string(SAMPLE) + "[BATTERY]\r\n" + lines).parsed;
}

static void TestShutdownLimitConfig() {
    // The two limits are independent of each other and of their order.
    for (const char* text : { "limit = 20\r\nshutdown_limit = 80\r\n", "Shutdown_Limit: 80 % # away\nlimit = 20" }) {
        const fan::ParseResult p = Battery(text);
        CHECK_EQ(p.chargeLimit, 20);
        CHECK_EQ(p.shutdownChargeLimit, 80);
        CHECK(p.chargeLimitEnabled);
        CHECK_EQ(p.badLines, 0);
    }
    CHECK_EQ(Battery("limit = 20").shutdownChargeLimit, fan::NO_CHARGE_LIMIT);
    CHECK_EQ(Battery("shutdown_limit = 0").shutdownChargeLimit, 0);
    CHECK_EQ(Battery("shutdown_limit = 80").chargeLimit, fan::NO_CHARGE_LIMIT);

    for (const char* text : { "shutdown_limit = 101", "shutdown_limit", "shutdown limit = 80", "shutdown_limit = no" }) {
        const fan::ParseResult p = Battery(text);
        CHECK_EQ(p.shutdownChargeLimit, fan::NO_CHARGE_LIMIT);
        CHECK(p.badChargeLimit);
        CHECK_EQ(p.badLines, 1);
    }
}

static void TestChargeLimitSwitch() {
    for (const char* text : { "enabled = no", "ENABLED=Off", "enabled : false ; comment", "enabled = 0#x" }) {
        const fan::ParseResult p = Battery(text);
        CHECK(!p.chargeLimitEnabled);
        CHECK_EQ(p.badLines, 0);
    }
    for (const char* text : { "enabled = yes", "enabled=ON", "enabled = True", "enabled = 1" }) {
        const fan::ParseResult p = Battery(std::string("enabled = no\n") + text);
        CHECK(p.chargeLimitEnabled);
        CHECK_EQ(p.badLines, 0);
    }
    // Not understood: reported, and the limits stay as they were.
    for (const char* text : { "enabled", "enabled =", "enabled = maybe", "enabled = no yes", "enabled = 2", "enabled = nope" }) {
        const fan::ParseResult p = Battery(text);
        CHECK(p.chargeLimitEnabled);
        CHECK(p.badChargeLimit);
        CHECK_EQ(p.badLines, 1);
    }
}

static void TestChargeLimitWhileAway() {
    // Both limits: one while on, the other while shut down or asleep.
    fan::ChargeLimits l = fan::ChargeLimitsFrom(Battery("limit = 20\nshutdown_limit = 80"));
    CHECK_EQ(fan::ChargeLimitFor(l, false), 20);
    CHECK_EQ(fan::ChargeLimitFor(l, true), 80);

    // 0 is a limit here too, not "none".
    l = fan::ChargeLimitsFrom(Battery("limit = 20\nshutdown_limit = 0"));
    CHECK_EQ(fan::ChargeLimitFor(l, true), 0);

    // No shutdown_limit: nothing changes when the laptop goes away.
    l = fan::ChargeLimitsFrom(Battery("limit = 20"));
    CHECK_EQ(fan::ChargeLimitFor(l, true), 20);

    // Switched off: normal charging is sent, and shutdown_limit is not used.
    l = fan::ChargeLimitsFrom(Battery("enabled = no\nlimit = 20\nshutdown_limit = 80"));
    CHECK_EQ(fan::ChargeLimitFor(l, false), 100);
    CHECK_EQ(fan::ChargeLimitFor(l, true), 100);
    CHECK_EQ(l.away, fan::NO_CHARGE_LIMIT);

    // Nothing configured: the battery is left alone.
    l = fan::ChargeLimitsFrom(Load(SAMPLE).parsed);
    CHECK_EQ(fan::ChargeLimitFor(l, false), fan::NO_CHARGE_LIMIT);
    CHECK_EQ(fan::ChargeLimitFor(l, true), fan::NO_CHARGE_LIMIT);
}

static void TestChargeLimitReadBack() {
    CHECK_EQ(fan::ChargePolicyFor(0), 4);
    CHECK_EQ(fan::ChargePolicyFor(60), 4);
    CHECK_EQ(fan::ChargePolicyFor(99), 4);
    CHECK_EQ(fan::ChargePolicyFor(100), 0);

    CHECK(fan::ChargeLimitMatches(60, 4, 60));
    CHECK(!fan::ChargeLimitMatches(60, 0, 60));  // stop level set, but the policy ignores it
    CHECK(!fan::ChargeLimitMatches(60, 4, 100)); // the value did not stick
    CHECK(fan::ChargeLimitMatches(100, 0, 60));  // standard charging: the stop level is irrelevant
    CHECK(!fan::ChargeLimitMatches(100, 4, 60));
    CHECK(fan::ChargeLimitMatches(60, 5, 60));   // other policy bits do not matter
    CHECK(fan::ChargeLimitMatches(100, 1, 60));
    CHECK(fan::ChargeLimitMatches(0, 4, 0));
}

static void TestChargeSchedule() {
    // Not configured: never due, even when asked.
    fan::ChargeSchedule s;
    CHECK(!fan::ChargeAttemptDue(s));
    fan::RequestCharge(s, fan::NO_CHARGE_LIMIT);
    CHECK(!fan::ChargeAttemptDue(s));

    // ... and such a request also ends an earlier one that was still pending.
    fan::RequestCharge(s, 80);
    fan::RequestCharge(s, fan::NO_CHARGE_LIMIT);
    for (int i = 0; i < 200; i++) CHECK(!fan::ChargeAttemptDue(s));

    // Success: sent once, then never again. 0 % is a limit like any other.
    fan::RequestCharge(s, 0);
    CHECK(fan::ChargeAttemptDue(s));
    fan::ChargeAttemptDone(s, true);
    for (int i = 0; i < 200; i++) CHECK(!fan::ChargeAttemptDue(s));

    // Failure: tried on these cycles only, slowly from the sixth on. Twice,
    // because a new request (resume, reconnect) must start the whole schedule again.
    const int expected[] = { 0, 1, 3, 7, 15, 31, 181, 331, 481 };
    for (int round = 0; round < 2; round++) {
        fan::RequestCharge(s, 60);
        int tries = 0;
        for (int cycle = 0; cycle < 600; cycle++) {
            if (!fan::ChargeAttemptDue(s)) continue;
            CHECK(tries < 9 && expected[tries] == cycle);
            tries++;
            fan::ChargeAttemptDone(s, false);
        }
        CHECK_EQ(tries, 9);
    }

    // It never gives up, and a late success ends it.
    for (int cycle = 0; cycle < 100000; cycle++) if (fan::ChargeAttemptDue(s)) fan::ChargeAttemptDone(s, false);
    int wait = 0;
    while (!fan::ChargeAttemptDue(s) && wait < 1000) wait++;
    CHECK(wait < fan::CHARGE_SLOW_RETRY_CYCLES);
    fan::ChargeAttemptDone(s, true);
    for (int i = 0; i < 1000; i++) CHECK(!fan::ChargeAttemptDue(s));

    // A request in the middle of a wait is acted on at once.
    fan::RequestCharge(s, 60);
    for (int i = 0; i < 4; i++) if (fan::ChargeAttemptDue(s)) fan::ChargeAttemptDone(s, false);
    CHECK(!fan::ChargeAttemptDue(s));
    fan::RequestCharge(s, 60);
    CHECK(fan::ChargeAttemptDue(s));
}

static void TestSafetyRules() {
    // Single low point: the floor still forces 100 % from FULL_SPEED_TEMP.
    {
        const Loaded l = Load("[CPU]\n80:10\n");
        CHECK_EQ(l.tables.cpu[30], 10);
        CHECK_EQ(l.tables.cpu[fan::FULL_SPEED_TEMP - 1], 10);
        CHECK_EQ(l.tables.cpu[fan::FULL_SPEED_TEMP], 100);
        CHECK_EQ(l.tables.cpu[120], 100);
    }
    // All-zero curve.
    {
        const Loaded l = Load("[CPU]\n40:0\n80:0\n[GPU]\n40:0\n");
        CHECK_EQ(l.tables.cpu[60], 0);
        CHECK_EQ(l.tables.cpu[fan::FULL_SPEED_TEMP - 1], 0);
        CHECK_EQ(l.tables.cpu[fan::FULL_SPEED_TEMP], 100);
        CHECK_EQ(l.tables.gpu[149], 100);
    }
    // Decreasing curve is flattened and flagged.
    {
        const Loaded l = Load("[CPU]\n40:30\n60:80\n70:40\n[GPU]\n40:30\n85:100\n");
        CHECK(l.flags & fan::CFG_CPU_ADJUSTED);
        CHECK(!(l.flags & fan::CFG_GPU_ADJUSTED));
        CHECK_EQ(l.tables.cpu[60], 80);
        CHECK_EQ(l.tables.cpu[70], 80);
        CHECK_EQ(l.tables.cpu[85], 80);
    }
    // Every table from every input is non-decreasing and 100 % when critical.
    const char* inputs[] = { SAMPLE, "[CPU]\n80:10\n", "[CPU]\n0:100\n149:0\n", "[GPU]\n50:50\n50:20\n50:90\n", "" };
    for (const char* in : inputs) {
        const Loaded l = Load(in);
        for (int t = 1; t < fan::TABLE_SIZE; t++) {
            CHECK(l.tables.cpu[t] >= l.tables.cpu[t - 1]);
            CHECK(l.tables.gpu[t] >= l.tables.gpu[t - 1]);
        }
        for (int t = fan::FULL_SPEED_TEMP; t < fan::TABLE_SIZE; t++) {
            CHECK_EQ(l.tables.cpu[t], 100);
            CHECK_EQ(l.tables.gpu[t], 100);
        }
    }
}

static void TestPercentToSpeed() {
    CHECK_EQ(fan::PercentToSpeed(-5), 0);
    CHECK_EQ(fan::PercentToSpeed(0), 0);
    CHECK_EQ(fan::PercentToSpeed(1), 3);
    CHECK_EQ(fan::PercentToSpeed(97), 223);
    CHECK_EQ(fan::PercentToSpeed(100), 229);
    CHECK_EQ(fan::PercentToSpeed(500), 229);
}

static void TestSensorTracking() {
    fan::SensorState s;
    // Never read successfully: fail-safe straight away.
    CHECK_EQ(fan::TrackSensor(s, false, 0), -1);

    CHECK_EQ(fan::TrackSensor(s, true, 62), 62);
    // Failures within the grace period hold the last good value...
    for (int i = 0; i < fan::SENSOR_GRACE_CYCLES; i++) CHECK_EQ(fan::TrackSensor(s, false, 0), 62);
    // ...then the fail-safe engages and stays engaged.
    CHECK_EQ(fan::TrackSensor(s, false, 0), -1);
    CHECK_EQ(fan::TrackSensor(s, false, 0), -1);
    // Recovery is immediate.
    CHECK_EQ(fan::TrackSensor(s, true, 55), 55);
    // Out-of-range readings are clamped into the table.
    CHECK_EQ(fan::TrackSensor(s, true, 400), fan::MAX_TEMP);
    CHECK_EQ(fan::TrackSensor(s, true, -7), 0);
}

static void TestHysteresis() {
    fan::TempFilter f;
    CHECK_EQ(fan::ApplyHysteresis(f, 54), 54);
    CHECK_EQ(fan::ApplyHysteresis(f, 56), 56); // rises immediately
    CHECK_EQ(fan::ApplyHysteresis(f, 54), 56); // small falls are ignored
    CHECK_EQ(fan::ApplyHysteresis(f, 53), 56);
    CHECK_EQ(fan::ApplyHysteresis(f, 52), 55); // follows a real fall, HYSTERESIS_C behind
    CHECK_EQ(fan::ApplyHysteresis(f, 40), 43);
    CHECK_EQ(fan::ApplyHysteresis(f, 44), 44);
}

// Runs the whole per-fan decision (averaging, hysteresis, slew limit) for one
// fan on the default CPU curve. Step() returns what was sent, or -1.
struct Sim {
    fan::FanState state;
    fan::TempFilter filter;
    fan::TempAverage average;
    fan::CurveTables tables;
    int writes = 0;

    Sim() { fan::BuildDefaultTables(tables); }

    int Step(int temp, bool writeSucceeds = true) {
        const int pct = fan::DecideFan(state, filter, average, tables.cpu, temp);
        if (pct >= 0) {
            writes++;
            if (writeSucceeds) fan::CommitFanPercent(state, pct);
        }
        return pct;
    }

    // Holds a temperature until the fan stops changing; returns the settled value.
    int Settle(int temp) {
        for (int i = 0; i < 200; i++) Step(temp);
        return state.appliedPercent;
    }
};

static void TestAverage() {
    fan::TempAverage a;
    CHECK_EQ(fan::PushSample(a, 45), 45);
    CHECK_EQ(fan::PushSample(a, 78), 62);      // (45+78)/2 rounded
    CHECK_EQ(fan::PushSample(a, 45), 56);
    CHECK_EQ(fan::PushSample(a, 45), 56);      // 78, 45, 45
    CHECK_EQ(fan::PushSample(a, 45), 45);      // spike has left the window
    fan::ResetAverage(a);
    CHECK_EQ(fan::PushSample(a, 60), 60);
}

static void TestRamp() {
    // First write starts at the low end of the curve, never above the target.
    {
        Sim s;
        CHECK_EQ(s.Step(78), 30);                 // curve minimum, not 97
        Sim cool;
        cool.tables.cpu[20] = 12;                 // a target below the curve's start value...
        cool.tables.cpu[0] = 30;
        CHECK_EQ(cool.Step(20), 12);              // ...is used as it is
    }
    // Rising: at most SLEW_UP_PERCENT per cycle, one write every cycle.
    {
        Sim s;
        CHECK_EQ(s.Settle(45), 38);
        int prev = 38, cycles = 0;
        while (s.state.appliedPercent != 97 && cycles < 50) {
            cycles++;
            const int pct = s.Step(78);
            CHECK(pct > prev);
            CHECK(pct - prev <= fan::SLEW_UP_PERCENT);
            prev = pct;
        }
        CHECK_EQ(s.state.appliedPercent, 97);
        CHECK(cycles <= 8);                       // 38 -> 97: reached within 16 s
        CHECK_EQ(s.Step(78), -1);
    }
    // Falling: nothing for WAIT_RAMP_DOWN_CYCLES, then SLEW_DOWN_PERCENT every cycle.
    {
        Sim s;
        s.Settle(78);                             // 97 %
        int prev = 97, firstWrite = 0, cycles = 0;
        while (cycles < 100) {
            cycles++;
            const int pct = s.Step(45);
            if (pct < 0) continue;
            if (!firstWrite) firstWrite = cycles;
            CHECK(pct < prev);
            CHECK(prev - pct <= fan::SLEW_DOWN_PERCENT);
            prev = pct;
        }
        CHECK(firstWrite >= fan::WAIT_RAMP_DOWN_CYCLES);
        // Settles HYSTERESIS_C above the reading.
        CHECK_EQ(s.state.appliedPercent, s.tables.cpu[45 + fan::HYSTERESIS_C]);
    }
    // At the emergency threshold the fan climbs faster, but still in bounded steps.
    {
        Sim s;
        s.Settle(45);                             // 38 %
        CHECK_EQ(s.Step(fan::EMERGENCY_TEMP_THRESHOLD), 38 + fan::SLEW_EMERGENCY_PERCENT);
        CHECK_EQ(s.Step(fan::EMERGENCY_TEMP_THRESHOLD), 38 + 2 * fan::SLEW_EMERGENCY_PERCENT);
        CHECK_EQ(s.Step(fan::EMERGENCY_TEMP_THRESHOLD), 100);
        // A lower target is never applied in a hurry, even when hot.
        s.tables.cpu[fan::EMERGENCY_TEMP_THRESHOLD - 1] = 60;
        CHECK_EQ(s.Step(fan::EMERGENCY_TEMP_THRESHOLD - 1), -1);
    }
}

// A single hot reading moves the fan a step or two at most, not to high speed.
static void TestSpikeIsAbsorbed() {
    Sim s;
    s.Settle(45);                                 // 38 %
    int peak = 38;
    for (int i = 0; i < 200; i++) {
        s.Step(i % 30 == 10 ? 78 : 45);           // one 2-second spike a minute
        if (s.state.appliedPercent > peak) peak = s.state.appliedPercent;
    }
    CHECK(peak <= 38 + 2 * fan::SLEW_UP_PERCENT);
}

static void TestNoHunting() {
    // Temperature swinging by less than the hysteresis, fast or slow: no writes
    // once settled.
    for (int period = 1; period <= 8; period++) {
        Sim s;
        s.Settle(56);
        const int before = s.writes;
        for (int i = 0; i < 400; i++) s.Step(((i / period) % 2) ? 54 : 56);
        CHECK_EQ(s.writes - before, 0);
    }
}

static void TestFailSafe() {
    // Sensor unusable (-1): heads for 100 % at the emergency rate, no single jump.
    Sim s;
    s.Settle(45);                                 // 38 %
    CHECK_EQ(s.Step(-1), 63);
    CHECK_EQ(s.Step(-1), 88);
    CHECK_EQ(s.Step(-1), 100);
    CHECK_EQ(s.Step(-1), -1);
    // The placeholder temperature does not linger in the average after recovery:
    // the fan starts coming down after the usual hold.
    int writes = 0;
    for (int i = 0; i < fan::WAIT_RAMP_DOWN_CYCLES + 1; i++) if (s.Step(45) >= 0) writes++;
    CHECK(writes >= 1);
    CHECK(s.state.appliedPercent < 100);

    // With a deliberately quiet user curve it still reaches 100 %.
    const Loaded l = Load("[CPU]\n80:10\n");
    fan::FanState st;
    fan::TempFilter f;
    fan::TempAverage a;
    CHECK_EQ(fan::DecideFan(st, f, a, l.tables.cpu, 50), 10);
    fan::CommitFanPercent(st, 10);
    int pct = 10;
    for (int i = 0; i < 4; i++) {
        pct = fan::DecideFan(st, f, a, l.tables.cpu, -1);
        fan::CommitFanPercent(st, pct);
    }
    CHECK_EQ(pct, 100);
    // The full-speed temperature on that curve leads to 100 % as well.
    fan::FanState st2;
    fan::TempFilter f2;
    fan::TempAverage a2;
    pct = fan::DecideFan(st2, f2, a2, l.tables.cpu, fan::FULL_SPEED_TEMP);
    CHECK_EQ(pct, 10);                            // first write: low end of the curve
    for (int i = 0; i < 4; i++) {
        fan::CommitFanPercent(st2, pct);
        pct = fan::DecideFan(st2, f2, a2, l.tables.cpu, fan::FULL_SPEED_TEMP);
    }
    CHECK_EQ(pct, 100);
}

static void TestFailedWritesAreRetried() {
    Sim s;
    // The very first write fails: keep asking for it every cycle.
    CHECK_EQ(s.Step(60, false), 30);
    CHECK_EQ(s.state.appliedPercent, -1);
    CHECK_EQ(s.Step(60, false), 30);
    CHECK_EQ(s.Step(60, true), 30);

    // A ramp step that fails is asked for again, and the fan does not skip ahead.
    CHECK_EQ(s.Step(60, false), 40);
    CHECK_EQ(s.state.appliedPercent, 30);
    CHECK_EQ(s.Step(60, false), 40);
    CHECK_EQ(s.Step(60, true), 40);
    CHECK_EQ(s.Step(60, true), 50);

    // A failed downward step is retried on the next cycle, not after a new hold.
    s.Settle(78);
    int pct = -1, cycles = 0;
    while (pct < 0 && cycles < 20) { cycles++; pct = s.Step(45, false); }
    CHECK_EQ(pct, 92);
    CHECK_EQ(s.Step(45, false), 92);
    CHECK_EQ(s.Step(45, true), 92);
    CHECK_EQ(s.Step(45, true), 87);
}

// After resume / reconnect the current value is sent again, without a jump.
static void TestRewriteRequest() {
    Sim s;
    s.Settle(60);                                 // 65 %
    CHECK_EQ(s.Step(60), -1);
    fan::RequestRewrite(s.state);
    CHECK_EQ(s.Step(60), 65);                     // same value, sent again
    CHECK_EQ(s.Step(60), -1);                     // only once

    // If the write fails, the request stays pending.
    fan::RequestRewrite(s.state);
    CHECK_EQ(s.Step(60, false), 65);
    CHECK_EQ(s.Step(60, true), 65);
    CHECK_EQ(s.Step(60), -1);

    // Combined with a pending ramp it just continues the ramp.
    fan::RequestRewrite(s.state);
    for (int i = 0; i < 3; i++) s.Step(78);
    CHECK(s.state.appliedPercent > 65);
    CHECK(s.state.appliedPercent <= 65 + 3 * fan::SLEW_UP_PERCENT);

    // Before anything has been written it changes nothing.
    Sim fresh;
    fan::RequestRewrite(fresh.state);
    CHECK_EQ(fresh.Step(78), 30);
}

// Small target changes do not start a ramp; larger ones do, and a ramp that
// has started runs all the way to its target.
static void TestWriteDeadband() {
    Sim s;
    CHECK_EQ(s.Settle(60), 65);
    const int before = s.writes;

    // 61 C -> target 67 %: two points away, inside the deadband.
    CHECK_EQ(s.Settle(61), 65);
    CHECK_EQ(s.writes, before);

    // 62 C -> target 69 %: outside the deadband, so the fan moves, and exactly to 69.
    CHECK_EQ(s.Settle(62), 69);
    CHECK_EQ(s.writes, before + 1);

    // A ramp under way does not stop a point or two short of its target.
    Sim r;
    r.Settle(45);                                 // 38 %
    CHECK_EQ(r.Settle(78), 97);                   // last step is 88 -> 97

    // Downwards: a small drop is ignored however long it lasts.
    Sim d;
    d.Settle(70);                                 // 85 %
    const int writes = d.writes;
    d.tables.cpu[70] = 83;                        // target now two points lower
    CHECK_EQ(d.Settle(70), 85);
    CHECK_EQ(d.writes, writes);

    // The deadband never holds the fan short of full speed...
    Sim f;
    f.Settle(80);                                 // 100 %
    f.state.appliedPercent = 98;                  // as if the fan were two points short
    CHECK_EQ(f.Step(80), 100);
    // ...and does not apply at the emergency threshold.
    Sim e;
    e.Settle(70);
    e.tables.cpu[fan::EMERGENCY_TEMP_THRESHOLD] = 87;   // hypothetical: two points up
    e.tables.cpu[fan::MAX_TEMP] = 87;
    CHECK_EQ(e.Step(fan::EMERGENCY_TEMP_THRESHOLD), 87);
}

// Alternating reads: one sensor per cycle in turn, except that a sensor
// without a usable value is read every cycle until it has one.
static void TestReadPlan() {
    // Healthy sensors: exactly one read per cycle, CPU on even cycles, GPU on odd.
    int cpuReads = 0, gpuReads = 0;
    for (unsigned cycle = 0; cycle < 100; cycle++) {
        const fan::ReadPlan plan = fan::PlanReads(cycle, false, false);
        CHECK(plan.readCpu != plan.readGpu);
        CHECK_EQ(plan.readCpu, (cycle % 2) == 0);
        cpuReads += plan.readCpu;
        gpuReads += plan.readGpu;
    }
    CHECK_EQ(cpuReads, 50);
    CHECK_EQ(gpuReads, 50);

    // First cycle / after resume: both need a value, so both are read.
    for (unsigned cycle = 0; cycle < 4; cycle++) {
        const fan::ReadPlan plan = fan::PlanReads(cycle, true, true);
        CHECK(plan.readCpu && plan.readGpu);
    }
    // A failing sensor is read every cycle; the healthy one keeps its turn.
    for (unsigned cycle = 0; cycle < 6; cycle++) {
        const fan::ReadPlan cpuBad = fan::PlanReads(cycle, true, false);
        CHECK(cpuBad.readCpu);
        CHECK_EQ(cpuBad.readGpu, (cycle % 2) == 1);
        const fan::ReadPlan gpuBad = fan::PlanReads(cycle, false, true);
        CHECK(gpuBad.readGpu);
        CHECK_EQ(gpuBad.readCpu, (cycle % 2) == 0);
    }
}

// A repeated (not freshly read) value must not be counted twice in the average.
static void TestRepeatedValueNotAveragedTwice() {
    fan::FanState st;
    fan::TempFilter f;
    fan::TempAverage a;
    fan::CurveTables t;
    fan::BuildDefaultTables(t);

    fan::DecideFan(st, f, a, t.cpu, 50, true);
    CHECK_EQ(a.count, 1);
    fan::DecideFan(st, f, a, t.cpu, 50, false);
    fan::DecideFan(st, f, a, t.cpu, 50, false);
    CHECK_EQ(a.count, 1);                         // repeats added nothing
    fan::DecideFan(st, f, a, t.cpu, 60, true);
    CHECK_EQ(a.count, 2);
    CHECK_EQ(fan::MeanOf(a, 0), 55);
    CHECK_EQ(fan::MeanOf(fan::TempAverage{}, 42), 42);

    // A critical value is acted on even when it is a repeat.
    fan::FanState st2;
    fan::TempFilter f2;
    fan::TempAverage a2;
    int pct = fan::DecideFan(st2, f2, a2, t.cpu, 50, true);
    fan::CommitFanPercent(st2, pct);
    pct = fan::DecideFan(st2, f2, a2, t.cpu, fan::EMERGENCY_TEMP_THRESHOLD, true);
    fan::CommitFanPercent(st2, pct);
    pct = fan::DecideFan(st2, f2, a2, t.cpu, fan::EMERGENCY_TEMP_THRESHOLD, false);
    CHECK(pct > st2.appliedPercent);
}

// End to end with alternating reads: a sudden load is still answered promptly,
// and exactly one sensor is read per cycle throughout.
static void TestAlternatingReadsStillTrackLoad() {
    for (int offset = 0; offset < 2; offset++) {     // the jump lands on, or just after, the CPU's turn
        Sim s;
        int held = 45, reads = 0, reachedAt = -1;
        bool needsRead = true;
        const int jumpAt = 100 + offset;
        for (int i = 0; i < 300; i++) {
            const int temp = (i >= jumpAt) ? 78 : 45;
            const fan::ReadPlan plan = fan::PlanReads(static_cast<unsigned>(i), needsRead, false);
            if (plan.readCpu) { held = temp; reads++; needsRead = false; }
            const int pct = fan::DecideFan(s.state, s.filter, s.average, s.tables.cpu, held, plan.readCpu);
            if (pct >= 0) fan::CommitFanPercent(s.state, pct);
            if (reachedAt < 0 && i >= jumpAt && s.state.appliedPercent == 97) reachedAt = i - jumpAt + 1;
        }
        CHECK_EQ(reads, 150);                        // every other cycle
        CHECK(reachedAt > 0 && reachedAt <= 7);      // 97 % within 14 s of the jump
    }
}

// The numbers the owner chose, pinned as literals so that changing any of
// them (or the code that uses them) fails a test.
static void TestChosenValuesArePinned() {
    CHECK_EQ(fan::FULL_SPEED_TEMP, 99);
    CHECK_EQ(fan::EMERGENCY_TEMP_THRESHOLD, 99);
    CHECK_EQ(fan::SLEW_UP_PERCENT, 10);
    CHECK_EQ(fan::SLEW_DOWN_PERCENT, 5);
    CHECK_EQ(fan::SLEW_EMERGENCY_PERCENT, 25);
    CHECK_EQ(fan::WAIT_RAMP_DOWN_CYCLES, 5);
    CHECK_EQ(fan::WRITE_DEADBAND_PERCENT, 3);
    CHECK_EQ(fan::TEMP_AVERAGE_SAMPLES, 3);
    CHECK_EQ(fan::HYSTERESIS_C, 3);
    CHECK_EQ(fan::SENSOR_GRACE_CYCLES, 5);

    // 100 % floor: from exactly 99 C, on a curve that never asks for more than 10 %.
    const Loaded quiet = Load("[CPU]\n80:10\n");
    CHECK_EQ(quiet.tables.cpu[98], 10);
    CHECK_EQ(quiet.tables.cpu[99], 100);
    CHECK_EQ(quiet.tables.cpu[149], 100);

    // Emergency rate: +10 at 98 C, +25 at 99 C.
    {
        fan::FanState st;
        st.appliedPercent = 40;
        CHECK_EQ(fan::NextFanPercent(st, 100, 98, 30), 50);
        fan::FanState hot;
        hot.appliedPercent = 40;
        CHECK_EQ(fan::NextFanPercent(hot, 100, 99, 30), 65);
    }

    // Sensor grace: exactly 5 failed reads are bridged, the 6th is not.
    {
        fan::SensorState sensor;
        fan::TrackSensor(sensor, true, 62);
        for (int i = 0; i < 5; i++) CHECK_EQ(fan::TrackSensor(sensor, false, 0), 62);
        CHECK_EQ(fan::TrackSensor(sensor, false, 0), -1);
    }

    // Hysteresis: a fall of exactly 3 C is ignored, 4 C is followed 3 C behind.
    {
        fan::TempFilter f;
        fan::ApplyHysteresis(f, 60);
        CHECK_EQ(fan::ApplyHysteresis(f, 57), 60);
        CHECK_EQ(fan::ApplyHysteresis(f, 56), 59);
    }
}

// The curve really is looked up with the average, not the latest reading.
static void TestAverageIsUsedForTheLookup() {
    // One reading of 60 C after a steady 45 C: mean 50 C -> 45 %, a 7-point
    // step. With the raw reading the target would be 65 % and the step 10.
    {
        Sim s;
        s.Settle(45);                             // 38 %
        CHECK_EQ(s.Step(60), 45);
    }
    // A single 78 C spike: the fan goes 38 -> 48 -> 57 and stops there. (Not
    // "nothing happens": one hot sample does move the fan a little.)
    {
        Sim s;
        s.Settle(45);
        CHECK_EQ(s.Step(78), 48);
        CHECK_EQ(s.Step(45), 57);                 // mean of 45, 78, 45 is 56 C -> 57 %
        CHECK_EQ(s.Step(45), -1);
    }
    // Losing the sensor empties the average: the stale hot readings must not
    // come back when the sensor does.
    {
        fan::FanState st;
        fan::TempFilter f;
        fan::TempAverage a;
        fan::CurveTables t;
        fan::BuildDefaultTables(t);
        for (int i = 0; i < 3; i++) fan::DecideFan(st, f, a, t.cpu, 80);
        fan::DecideFan(st, f, a, t.cpu, -1);
        fan::DecideFan(st, f, a, t.cpu, 45);
        CHECK_EQ(a.count, 1);
        CHECK_EQ(fan::MeanOf(a, 0), 45);
    }
}

// Ramp rules, driven directly so that each one is isolated.
static void TestRampRulesInIsolation() {
    // Slowing down: nothing for 4 cycles, first step on exactly the 5th, then every cycle.
    {
        fan::FanState st;
        st.appliedPercent = 80;
        for (int i = 0; i < 4; i++) CHECK_EQ(fan::NextFanPercent(st, 60, 50, 30), -1);
        CHECK_EQ(fan::NextFanPercent(st, 60, 50, 30), 75);
        fan::CommitFanPercent(st, 75);
        CHECK_EQ(fan::NextFanPercent(st, 60, 50, 30), 70);
    }
    // The 5-cycle wait starts again if the target comes back up to the applied value...
    {
        fan::FanState st;
        st.appliedPercent = 80;
        for (int i = 0; i < 4; i++) CHECK_EQ(fan::NextFanPercent(st, 60, 50, 30), -1);
        CHECK_EQ(fan::NextFanPercent(st, 80, 50, 30), -1);          // back to equal
        for (int i = 0; i < 4; i++) CHECK_EQ(fan::NextFanPercent(st, 60, 50, 30), -1);
        CHECK_EQ(fan::NextFanPercent(st, 60, 50, 30), 75);
    }
    // ...or rises above it.
    {
        fan::FanState st;
        st.appliedPercent = 80;
        for (int i = 0; i < 4; i++) CHECK_EQ(fan::NextFanPercent(st, 60, 50, 30), -1);
        CHECK_EQ(fan::NextFanPercent(st, 90, 50, 30), 90);
        fan::CommitFanPercent(st, 90);
        for (int i = 0; i < 4; i++) CHECK_EQ(fan::NextFanPercent(st, 60, 50, 30), -1);
        CHECK_EQ(fan::NextFanPercent(st, 60, 50, 30), 85);
    }
    // A downward step never goes past the target.
    {
        fan::FanState st;
        st.appliedPercent = 60;
        for (int i = 0; i < 4; i++) CHECK_EQ(fan::NextFanPercent(st, 57, 50, 30), -1);
        CHECK_EQ(fan::NextFanPercent(st, 57, 50, 30), 57);          // not 55
    }
    // Deadband: 3 points away moves, 2 points away does not, in either direction.
    {
        fan::FanState up3, up2, down2;
        up3.appliedPercent = up2.appliedPercent = down2.appliedPercent = 60;
        CHECK_EQ(fan::NextFanPercent(up3, 63, 50, 30), 63);
        CHECK_EQ(fan::NextFanPercent(up2, 62, 50, 30), -1);
        for (int i = 0; i < 20; i++) CHECK_EQ(fan::NextFanPercent(down2, 58, 50, 30), -1);
    }
    // A ramp that has started runs to its target even when the last bit is
    // inside the deadband: 38 -> 48 leaves 2 points, and they are still taken.
    {
        fan::FanState st;
        st.appliedPercent = 38;
        CHECK_EQ(fan::NextFanPercent(st, 50, 50, 30), 48);
        fan::CommitFanPercent(st, 48);
        CHECK_EQ(fan::NextFanPercent(st, 50, 50, 30), 50);
        fan::CommitFanPercent(st, 50);
        CHECK_EQ(fan::NextFanPercent(st, 50, 50, 30), -1);
        // Without a ramp under way the same 2 points are ignored.
        fan::FanState idle;
        idle.appliedPercent = 48;
        CHECK_EQ(fan::NextFanPercent(idle, 50, 50, 30), -1);
    }
}

// --- The controller (what main.cpp's control cycle runs) -----------------

// A fake embedded controller plus the same sequence main.cpp follows.
struct Rig {
    fan::Controller c;
    fan::CurveTables t;
    int cpu = 45, gpu = 40;            // what the sensors would return
    bool cpuWorks = true, gpuWorks = true, gpuHasNumber = true;
    bool writesWork = true;
    int cpuReads = 0, gpuReads = 0, cpuWrites = 0, gpuWrites = 0;
    fan::ReadPlan plan = { false, false };
    fan::FanOrders orders = { -1, -1 };

    Rig() { fan::BuildDefaultTables(t); }

    void Cycle() {
        plan = fan::PlanCycle(c);
        cpuReads += plan.readCpu;
        gpuReads += plan.readGpu;
        orders = fan::RunCycle(c, t, plan, fan::MakeSensorInput(cpuWorks, true, cpu),
            fan::MakeSensorInput(gpuWorks, gpuHasNumber, gpu));
        if (orders.cpuPercent >= 0) { cpuWrites++; if (writesWork) fan::CommitFanPercent(c.cpuFan, orders.cpuPercent); }
        if (orders.gpuPercent >= 0) { gpuWrites++; if (writesWork) fan::CommitFanPercent(c.gpuFan, orders.gpuPercent); }
    }
    void Run(int cycles) { for (int i = 0; i < cycles; i++) Cycle(); }
};

static void TestSensorInput() {
    CHECK(fan::MakeSensorInput(true, true, 50).ok);
    CHECK(!fan::MakeSensorInput(false, true, 50).ok);   // the call failed
    CHECK(!fan::MakeSensorInput(true, false, 50).ok);   // the call returned no number
    CHECK(!fan::MakeSensorInput(true, true, 0).ok);     // 0 C is not a believable reading
    CHECK(!fan::MakeSensorInput(true, true, -3).ok);
}

static void TestControllerAlternatesReads() {
    Rig r;
    r.Cycle();
    CHECK(r.plan.readCpu && r.plan.readGpu);      // first cycle: both
    CHECK_EQ(r.c.cpuTemp, 45);
    CHECK_EQ(r.c.gpuTemp, 40);
    CHECK_EQ(r.orders.cpuPercent, 30);            // first write: low end of the curve
    CHECK_EQ(r.orders.gpuPercent, 30);

    for (int i = 0; i < 100; i++) {
        r.Cycle();
        CHECK(r.plan.readCpu != r.plan.readGpu);  // then exactly one per cycle
    }
    CHECK_EQ(r.cpuReads, 1 + 50);
    CHECK_EQ(r.gpuReads, 1 + 50);

    // Both fans are still driven every cycle: a sudden load reaches both.
    r.cpu = 78;
    r.gpu = 75;
    r.Run(20);
    CHECK_EQ(r.c.cpuFan.appliedPercent, 97);
    CHECK_EQ(r.c.gpuFan.appliedPercent, 90);
}

static void TestControllerCpuSensorLoss() {
    Rig r;
    r.cpu = 60;
    r.Run(40);                                    // settled at 65 %
    CHECK_EQ(r.c.cpuFan.appliedPercent, 65);

    r.cpuWorks = false;
    const int readsBefore = r.cpuReads;
    r.Cycle();                                    // may or may not be the CPU's turn
    r.Cycle();
    // From the first failed read on, the CPU sensor is read every cycle.
    for (int i = 0; i < 4; i++) { r.Cycle(); CHECK(r.plan.readCpu); }
    CHECK(r.cpuReads - readsBefore >= 5);
    // 5 failed reads are bridged with the last value; the 6th trips the fail-safe.
    r.Run(3);
    CHECK_EQ(r.c.cpuTemp, -1);
    r.Run(3);
    CHECK_EQ(r.c.cpuFan.appliedPercent, 100);     // reached at +25 per cycle
    // The GPU fan keeps running from its own sensor.
    CHECK_EQ(r.c.gpuTemp, 40);
    CHECK(!r.c.gpuFollowsCpu);

    // Recovery is noticed on the very next cycle, and reads go back to alternating.
    r.cpuWorks = true;
    r.Cycle();
    CHECK_EQ(r.c.cpuTemp, 60);
    r.Cycle();
    r.Cycle();
    CHECK(r.plan.readCpu != r.plan.readGpu);
}

static void TestControllerGpuSensorLoss() {
    // Each way the GPU sensor can be unusable: the call fails, it returns no
    // number, or it returns 0.
    for (int kind = 0; kind < 3; kind++) {
        Rig r;
        r.cpu = 90;                               // CPU hot: 100 % on the CPU curve
        r.gpu = 70;
        r.Run(40);
        CHECK_EQ(r.c.gpuFan.appliedPercent, 83);
        CHECK(!r.c.gpuFollowsCpu);

        if (kind == 0) r.gpuWorks = false;
        if (kind == 1) r.gpuHasNumber = false;
        if (kind == 2) r.gpu = 0;

        // During the grace period the last good value is used...
        r.Cycle();
        r.Cycle();
        CHECK_EQ(r.c.gpuTemp, 70);
        CHECK(!r.c.gpuFollowsCpu);
        // ...then the GPU fan follows the CPU temperature instead of treating
        // the GPU as cold.
        r.Run(10);
        CHECK(r.c.gpuFollowsCpu);
        CHECK_EQ(r.c.gpuSensorTemp, -1);
        CHECK_EQ(r.c.gpuTemp, 90);
        r.Run(10);
        CHECK_EQ(r.c.gpuFan.appliedPercent, 100);

        // Once it has fallen back, the dead sensor is only tried on its own turn.
        const int gpuReads = r.gpuReads, cpuReads = r.cpuReads;
        r.Run(20);
        CHECK_EQ(r.gpuReads - gpuReads, 10);
        CHECK_EQ(r.cpuReads - cpuReads, 10);

        // When it comes back, the fan uses it again, without CPU readings
        // left over in its average.
        r.gpuWorks = true;
        r.gpuHasNumber = true;
        r.gpu = 50;
        r.Run(3);
        CHECK(!r.c.gpuFollowsCpu);
        CHECK_EQ(r.c.gpuTemp, 50);
        CHECK_EQ(fan::MeanOf(r.c.gpuAverage, 0), 50);
    }
}

// One stray 0 from the GPU sensor must not move the GPU fan.
static void TestControllerIgnoresGpuGlitch() {
    Rig r;
    r.cpu = 90;
    r.gpu = 70;
    r.Run(40);
    const int writes = r.gpuWrites;
    CHECK_EQ(r.c.gpuFan.appliedPercent, 83);
    // Make the 0 land on a cycle where the GPU is actually read.
    r.gpu = 0;
    do { r.Cycle(); } while (!r.plan.readGpu);
    r.gpu = 70;
    r.Run(40);
    CHECK_EQ(r.gpuWrites, writes);
    CHECK_EQ(r.c.gpuFan.appliedPercent, 83);
    CHECK(!r.c.gpuFollowsCpu);
}

static void TestControllerBothSensorsLost() {
    Rig r;
    r.Run(20);
    r.cpuWorks = false;
    r.gpuWorks = false;
    r.Run(30);
    CHECK_EQ(r.c.cpuTemp, -1);
    CHECK_EQ(r.c.gpuTemp, -1);
    CHECK_EQ(r.c.cpuFan.appliedPercent, 100);
    CHECK_EQ(r.c.gpuFan.appliedPercent, 100);
}

// A machine whose GPU sensor never works: the GPU fan runs from the CPU
// temperature from the start, and the sensor is not hammered every cycle.
static void TestControllerWithoutGpuSensor() {
    Rig r;
    r.gpuWorks = false;
    r.cpu = 70;
    r.Run(60);
    CHECK(r.c.gpuFollowsCpu);
    CHECK_EQ(r.c.gpuTemp, 70);
    CHECK_EQ(r.c.gpuFan.appliedPercent, r.t.gpu[70]);
    CHECK(r.gpuReads <= 32);
}

static void TestControllerRefreshAndRetries() {
    Rig r;
    r.cpu = 60;
    r.gpu = 55;
    r.Run(40);
    CHECK_EQ(r.orders.cpuPercent, -1);
    CHECK_EQ(r.orders.gpuPercent, -1);

    // After resume / reconnect: both sensors are read and both values re-sent, unchanged.
    fan::RequestRefresh(r.c);
    r.Cycle();
    CHECK(r.plan.readCpu && r.plan.readGpu);
    CHECK_EQ(r.orders.cpuPercent, 65);
    CHECK_EQ(r.orders.gpuPercent, r.t.gpu[55]);
    r.Cycle();
    CHECK(r.plan.readCpu != r.plan.readGpu);
    CHECK_EQ(r.orders.cpuPercent, -1);

    // A write that fails is asked for again every cycle until it succeeds.
    fan::RequestRefresh(r.c);
    r.writesWork = false;
    r.Run(3);
    CHECK_EQ(r.orders.cpuPercent, 65);
    CHECK_EQ(r.orders.gpuPercent, r.t.gpu[55]);
    r.writesWork = true;
    r.Cycle();
    r.Cycle();
    CHECK_EQ(r.orders.cpuPercent, -1);
    CHECK_EQ(r.orders.gpuPercent, -1);
}

// Whatever the temperatures do, no single write exceeds the slew limits.
static void TestSlewLimitHoldsForAnyInput() {
    unsigned seed = 2024;
    const auto next = [&seed]() { seed = seed * 1664525u + 1013904223u; return seed >> 8; };

    for (int round = 0; round < 2000; round++) {
        Sim s;
        int prev = -1;
        for (int i = 0; i < 300; i++) {
            int temp;
            switch (next() % 6) {
            case 0: temp = -1; break;                                  // sensor lost
            case 1: temp = static_cast<int>(next() % 150); break;      // anything
            case 2: temp = 95 + static_cast<int>(next() % 10); break;  // around the thresholds
            default: temp = 40 + static_cast<int>(next() % 45); break; // ordinary
            }
            const bool ok = (next() % 5) != 0;
            const int pct = s.Step(temp, ok);
            if (pct < 0) continue;
            CHECK(pct >= 0 && pct <= 100);
            if (prev < 0) {
                CHECK(pct <= s.tables.cpu[0]);                         // first write: low end
            }
            else {
                const bool critical = (temp < 0 || temp >= fan::EMERGENCY_TEMP_THRESHOLD);
                CHECK(pct - prev <= (critical ? fan::SLEW_EMERGENCY_PERCENT : fan::SLEW_UP_PERCENT));
                CHECK(prev - pct <= fan::SLEW_DOWN_PERCENT);
            }
            if (ok) prev = pct;
        }
    }
}

// Random garbage must never crash, read out of bounds, or produce an unsafe table.
static void TestFuzz() {
    unsigned seed = 12345;
    const auto next = [&seed]() { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    const char alphabet[] = "0123456789:[]CPUGcpug# \t\r\n;-x\xEF\xBB\xBF";

    for (int round = 0; round < 20000; round++) {
        std::string s;
        const int len = static_cast<int>(next() % 200);
        for (int i = 0; i < len; i++) s.push_back(alphabet[next() % (sizeof(alphabet) - 1)]);
        if (round % 50 == 0) s.push_back('\0');

        const Loaded l = Load(s);
        CHECK(l.parsed.cpuCount >= 0 && l.parsed.cpuCount <= fan::MAX_CURVE_POINTS);
        CHECK(l.parsed.gpuCount >= 0 && l.parsed.gpuCount <= fan::MAX_CURVE_POINTS);
        bool sane = true;
        for (int t = 0; t < fan::TABLE_SIZE; t++) {
            const int c = l.tables.cpu[t], g = l.tables.gpu[t];
            if (c < 0 || c > 100 || g < 0 || g > 100) sane = false;
            if (t > 0 && (c < l.tables.cpu[t - 1] || g < l.tables.gpu[t - 1])) sane = false;
            if (t >= fan::FULL_SPEED_TEMP && (c != 100 || g != 100)) sane = false;
        }
        CHECK(sane);

        // Drive the control logic with random temperatures on this table.
        fan::FanState st;
        fan::TempFilter f;
        fan::TempAverage avg;
        for (int i = 0; i < 50; i++) {
            const int temp = static_cast<int>(next() % 400) - 100; // includes invalid values
            const int pct = fan::DecideFan(st, f, avg, l.tables.cpu, temp);
            CHECK(pct >= -1 && pct <= 100);
            if (pct >= 0 && (next() % 4) != 0) fan::CommitFanPercent(st, pct);
        }
    }
}

int main() {
    TestDefaultCurve();
    TestSampleConfigMatchesDefault();
    TestUnusableInputFallsBackToDefault();
    TestTolerantFormatting();
    TestMalformedLinesRejected();
    TestChargeLimitConfig();
    TestShutdownLimitConfig();
    TestChargeLimitSwitch();
    TestChargeLimitWhileAway();
    TestChargeLimitReadBack();
    TestChargeSchedule();
    TestSafetyRules();
    TestPercentToSpeed();
    TestSensorTracking();
    TestHysteresis();
    TestAverage();
    TestRamp();
    TestSpikeIsAbsorbed();
    TestNoHunting();
    TestFailSafe();
    TestFailedWritesAreRetried();
    TestRewriteRequest();
    TestWriteDeadband();
    TestChosenValuesArePinned();
    TestAverageIsUsedForTheLookup();
    TestRampRulesInIsolation();
    TestReadPlan();
    TestSensorInput();
    TestControllerAlternatesReads();
    TestControllerCpuSensorLoss();
    TestControllerGpuSensorLoss();
    TestControllerIgnoresGpuGlitch();
    TestControllerBothSensorsLost();
    TestControllerWithoutGpuSensor();
    TestControllerRefreshAndRetries();
    TestRepeatedValueNotAveragedTwice();
    TestAlternatingReadsStillTrackLoad();
    TestSlewLimitHoldsForAnyInput();
    TestFuzz();

    std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
