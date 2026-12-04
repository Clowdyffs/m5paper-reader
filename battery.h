// Battery state-of-charge estimate (pure logic, no Arduino calls, so it can
// also be built and simulated on a PC).
//
// The M5Paper has no fuel gauge, only the cell voltage on an ADC pin, and a
// Li-ion cell's voltage is a poor gauge in the middle of its range: from 60 %
// to 40 % it only falls ~70 mV. Worse, the reading has a fixed error of its
// own: the ADC and its divider are good to ~1 % (40 mV), and readings are
// taken under ~80 mA of load, which sags the voltage by an unknown amount.
// 40 mV is 5 points near full and over 10 in the middle.
//
// So the estimate combines (a small extended Kalman filter, 3 states):
//  - pct:  the charge. Counted down from the time spent awake, asleep and
//          on WiFi, at a rough cost for each. Smooth, flat-curve-proof.
//  - rate: % per counted mAh. The costs above are guesses and the cell
//          ages, so the filter learns the scale.
//  - bias: reading minus true resting voltage (ADC error + sag), learned.
// A full charge is an exact anchor (100 %). From there the readings say both
// how fast the charge goes and how far off the ADC is: near full the curve is
// steep, so a reading pins the bias; further down the drop pins the rate.
// That carries the estimate through the flat middle, where voltage readings
// are given little weight.
//
// Repeated readings share errors that don't average out (the curve isn't this
// cell's exact curve), so the filter only takes a reading once per
// BATT_STEP_PCT of counted use, and right after a power-on.
#pragma once
#include <stdint.h>
#include <math.h>

#define BATT_CAP_MAH     1150.0f  // M5Paper cell, nominal
#define BATT_MA_AWAKE    80.0f    // CPU on, panel idle or refreshing (rough)
#define BATT_MA_WIFI     90.0f    // extra while the radio is on (rough)
#define BATT_MA_SLEEP    10.0f    // light sleep (rough)
#define BATT_FULL_MV     4180     // reading at/above this: full or on the charger
#define BATT_BIAS0_MV    (-10)    // initial bias guess (load sag), and its 1 sigma:
#define BATT_BIAS_SIGMA  40.0f
#define BATT_MV_SIGMA    20.0f    // reading error beyond the bias (mostly curve mismatch), 1 sigma
#define BATT_STEP_PCT    1.0f     // counted use between readings the filter takes
#define BATT_SETTLE_PCT  3.0f     // after a charge, ignore readings this long (surface charge)
#define BATT_COUNT_ERR   0.15f    // count error, as a fraction of the counted use

// Resting voltage of a single Li-ion cell at each 5 % step, 100 % first
static const int16_t battCurve[] = { 4200, 4150, 4110, 4080, 4020, 3980, 3950, 3910, 3870, 3850,
                                     3840, 3820, 3800, 3790, 3770, 3750, 3730, 3710, 3690, 3610, 3270 };
static const int battCurveN = sizeof(battCurve) / sizeof(battCurve[0]);

// Resting voltage -> %, and the curve's slope there (mV per %)
static inline float battVoltPct(float mv, float* slope = nullptr) {
    for (int i = 1; i < battCurveN; i++) {
        if (mv >= battCurve[i] || i == battCurveN - 1) {
            float s = (battCurve[i - 1] - battCurve[i]) / 5.0f;
            if (slope) *slope = s;
            float p = (battCurveN - 1 - i) * 5 + (mv - battCurve[i]) / s;
            return p > 100 ? 100 : p < 0 ? 0 : p;
        }
    }
    return 0;
}

// % -> resting voltage, and the slope there (mV per %)
static inline float battPctVolt(float pct, float* slope) {
    if (pct > 100) pct = 100;
    if (pct < 0) pct = 0;
    int i = (int)((100 - pct) / 5);          // segment [i, i+1]
    if (i > battCurveN - 2) i = battCurveN - 2;
    float s = (battCurve[i] - battCurve[i + 1]) / 5.0f;
    *slope = s;
    return battCurve[i] - (100 - i * 5 - pct) * s;
}

struct BattState {
    float pct, rate, bias;            // state
    float pp, pr, pb, rr, rb, bb;     // covariance (symmetric)
    float stepMah;                    // counted use since the last reading taken
    int   lastMv;                     // last raw reading
    int   fullMv;                     // reading when last seen full / on the charger
    bool  valid;                      // false until the first reading
};

static const float battRate0 = 100.0f / BATT_CAP_MAH;

static inline void battInit(BattState& b) {
    b.valid = false;
    b.pct = 50;
    b.rate = battRate0;
    b.bias = BATT_BIAS0_MV;
    b.pp = 2500; b.pr = 0; b.pb = 0;
    b.rr = (0.5f * battRate0) * (0.5f * battRate0); b.rb = 0;
    b.bb = BATT_BIAS_SIGMA * BATT_BIAS_SIGMA;
    b.stepMah = 0;
    b.lastMv = 0;
    b.fullMv = 0;
}

// Start the charge again from a reading (after charging). Keep the rate and
// bias. Full is an exact anchor (exact on the charger, onCharger, and within a
// few % after a charge with the power off); otherwise the charge comes from
// the voltage, so its error is tied to the bias's.
static inline void battRestart(BattState& b, int mv, bool onCharger) {
    if (mv >= BATT_FULL_MV) {
        b.pct = 100;
        b.pp = onCharger ? 1 : 9; b.pr = 0; b.pb = 0;
        b.fullMv = mv;
        b.stepMah = -(BATT_SETTLE_PCT - BATT_STEP_PCT) / b.rate;
        return;
    }
    float slope;
    b.pct = battVoltPct(mv - b.bias, &slope);
    b.pp = (b.bb + BATT_MV_SIGMA * BATT_MV_SIGMA) / (slope * slope);
    b.pr = 0;
    b.pb = -b.bb / slope;
    b.stepMah = -(BATT_SETTLE_PCT - BATT_STEP_PCT) / b.rate;
}

// Keep the covariance a valid one (rounding in float can break it, and the
// filter then runs away): variances above a floor, correlations below 1.
static inline void battKeepValid(BattState& b) {
    const float rr0 = (0.02f * battRate0) * (0.02f * battRate0);
    if (!(b.pp >= 0.25f)) b.pp = 0.25f;
    if (!(b.rr >= rr0)) b.rr = rr0;
    if (!(b.bb >= 4)) b.bb = 4;
    float m;
    m = 0.95f * sqrtf(b.pp * b.rr); if (b.pr > m) b.pr = m; else if (!(b.pr >= -m)) b.pr = -m;
    m = 0.95f * sqrtf(b.pp * b.bb); if (b.pb > m) b.pb = m; else if (!(b.pb >= -m)) b.pb = -m;
    m = 0.95f * sqrtf(b.rr * b.bb); if (b.rb > m) b.rb = m; else if (!(b.rb >= -m)) b.rb = -m;
}

// Counted use (mAh) since the last call
static inline void battCount(BattState& b, float mah) {
    if (!b.valid || mah <= 0) return;
    float d = b.rate * mah;
    b.pct -= d;
    if (b.pct < 0) b.pct = 0;
    // P = F P F' + Q, F = [1 -mah 0; 0 1 0; 0 0 1]
    float q = BATT_COUNT_ERR * d;
    b.pp += -2 * mah * b.pr + mah * mah * b.rr + q * q;
    b.pr -= mah * b.rr;
    b.pb -= mah * b.rb;
    b.rr += (0.001f * battRate0) * (0.001f * battRate0) * mah;   // slow ageing
    b.bb += 0.1f * mah;                                            // temperature, etc.
    b.stepMah += mah;
}

// A quiet raw reading (mV). rested: the first one after a power-on.
static inline void battMeasure(BattState& b, int mv, bool rested) {
    int prevMv = b.lastMv;
    b.lastMv = mv;
    if (!b.valid) {
        b.valid = true;
        battRestart(b, mv, false);
        return;
    }
    float slope;
    float expect = battPctVolt(b.pct, &slope) + b.bias;
    float innov = mv - expect;
    float s = slope * slope * b.pp + 2 * slope * b.pb + b.bb + BATT_MV_SIGMA * BATT_MV_SIGMA;

    // Still on the charger: the reading holds at the charger's level (it
    // wobbles ~10 mV with the load) instead of falling away from it. (A cell that has just come off the charger can
    // read above BATT_FULL_MV for a few %, when the ADC reads high, so that
    // alone doesn't mean full.)
    if (mv >= BATT_FULL_MV && b.fullMv && mv >= b.fullMv - 15) {
        int top = b.fullMv;
        battRestart(b, mv, mv <= top + 2);   // still rising: not in the final phase yet
        if (top > b.fullMv) b.fullMv = top;
        return;
    }
    // Charged since the last reading (the voltage went up, or reads far above
    // the count): start the count again.
    if ((prevMv && mv > prevMv + 25) || innov > 4 * sqrtf(s) + 20) {
        battRestart(b, mv, false);
        return;
    }
    b.fullMv = 0;   // discharging
    if (b.stepMah < 0 || (!rested && b.rate * b.stepMah < BATT_STEP_PCT)) return;
    b.stepMah = 0;

    // EKF update, H = [slope 0 1]
    float hp = slope * b.pp + b.pb;   // (P H')
    float hr = slope * b.pr + b.rb;
    float hb = slope * b.pb + b.bb;
    float kp = hp / s, kr = hr / s, kb = hb / s;
    b.pct += kp * innov;
    b.rate += kr * innov;
    b.bias += kb * innov;
    b.pp -= kp * hp; b.pr -= kp * hr; b.pb -= kp * hb;
    b.rr -= kr * hr; b.rb -= kr * hb;
    b.bb -= kb * hb;

    // Keep it plausible
    if (b.rate < 0.33f * battRate0) b.rate = 0.33f * battRate0;
    if (b.rate > 3.0f * battRate0) b.rate = 3.0f * battRate0;
    if (b.bias < -150) b.bias = -150;
    if (b.bias > 100) b.bias = 100;
    if (b.pct > 100) b.pct = 100;
    if (b.pct < 0) b.pct = 0;
    battKeepValid(b);
}

static inline int battShownPct(const BattState& b) {
    int p = (int)lroundf(b.pct);
    return p < 0 ? 0 : p > 100 ? 100 : p;
}
