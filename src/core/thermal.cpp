#include "core/thermal.hpp"

#include <algorithm>
#include <cmath>

namespace hb {

using namespace std::chrono;

namespace {

constexpr auto kMaxGap = minutes{20};
// After a gap in the readings (a Wi-Fi-off night) a sensor needs a while to settle: a thermostat's
// built-in sensor reads low while its radio was idle and catches up within minutes - which would
// look like the room warming by itself. The first hour after a gap is left out.
constexpr auto kSettle = minutes{60};
constexpr auto kWindow = minutes{90};
constexpr auto kBurstMin = minutes{10};    // a heating run shorter than this says little
constexpr auto kBurstAfter = minutes{30};  // the warmest reading after switch-off counts up to this
constexpr double kMinIndoorOutdoorGap = 3.0;  // below this, cooling says little about the loss
constexpr auto kCap = hours{48};

double median(std::vector<double> v) {
    std::ranges::sort(v);
    const auto n = v.size();
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

struct Window {
    double rate;     // °C per hour
    double indoor;   // mean
    double outdoor;  // mean
    bool heating;
};

// Back-to-back windows of at least kWindow inside runs of the same heating state, with no gaps and
// a known outdoor temperature. Temperatures come in 0.1 degree steps, so windows must not be short.
std::vector<Window> windows(const std::vector<ThermalSample>& s) {
    std::vector<Window> out;
    std::size_t i = 0;
    while (i < s.size()) {
        if (!s[i].outdoor) { ++i; continue; }
        std::size_t j = i;
        while (j + 1 < s.size() && s[j + 1].heating == s[i].heating && s[j + 1].at - s[j].at <= kMaxGap &&
               s[j + 1].outdoor && s[j].at - s[i].at < kWindow) {
            ++j;
        }
        if (s[j].at - s[i].at < kWindow) { i = j + 1; continue; }
        double indoor = 0, outdoor = 0;
        for (std::size_t k = i; k <= j; ++k) { indoor += s[k].temperature; outdoor += *s[k].outdoor; }
        const double n = static_cast<double>(j - i + 1);
        const double h = duration<double, std::ratio<3600>>(s[j].at - s[i].at).count();
        out.push_back({(s[j].temperature - s[i].temperature) / h, indoor / n, outdoor / n, s[i].heating});
        i = j;  // the next window starts where this one ended
    }
    return out;
}

}  // namespace

ThermalModel fitThermalModel(const std::vector<ThermalSample>& all) {
    ThermalModel m;
    std::vector<ThermalSample> samples;
    std::optional<Instant> settledAt;
    for (std::size_t i = 0; i < all.size(); ++i) {
        if (i > 0 && all[i].at - all[i - 1].at > kMaxGap) settledAt = all[i].at + kSettle;
        if (settledAt && all[i].at < *settledAt) continue;
        samples.push_back(all[i]);
    }
    const auto ws = windows(samples);
    std::vector<double> losses;
    for (const auto& w : ws) {
        const double gap = w.indoor - w.outdoor;
        // A room that warmed without heating had heat from elsewhere (sun, PCs, people, a warm room
        // next door): it tells nothing about how fast the room loses heat, so it is left out rather
        // than counted as "does not cool" (which would store too little heat for an off period).
        if (!w.heating && gap >= kMinIndoorOutdoorGap && w.rate < 0) losses.push_back(-w.rate / gap);
    }
    m.coolingStretches = static_cast<int>(losses.size());
    m.loss = losses.empty() ? 0.0 : median(losses);
    std::vector<double> gains;
    for (const auto& w : ws) {
        if (w.heating) gains.push_back(w.rate + m.loss * (w.indoor - w.outdoor));
    }
    m.heatingStretches = static_cast<int>(gains.size());
    m.gain = gains.empty() ? 0.0 : median(gains);

    // No long heating runs: the gain from short ones. From switch-on to the warmest reading up to
    // kBurstAfter after switch-off (the sensor and the air lag the heater), corrected for what the room
    // lost meanwhile: rise = gain x heating time - loss x (indoor - outdoor) x the whole span.
    if (m.heatingStretches < 3 && m.coolingStretches >= 3) {
        std::vector<double> bursts;
        for (std::size_t i = 0; i < samples.size(); ++i) {
            // A switch-on, seen: the sample before it is recent and not heating.
            if (i == 0 || !samples[i].heating || samples[i - 1].heating || samples[i].at - samples[i - 1].at > kMaxGap) continue;
            std::size_t off = i;  // the first sample not heating
            while (off < samples.size() && samples[off].heating &&
                   (off == i || samples[off].at - samples[off - 1].at <= kMaxGap)) {
                ++off;
            }
            if (off >= samples.size() || !samples[off - 1].heating || samples[off].at - samples[off - 1].at > kMaxGap) continue;
            const auto heated = samples[off].at - samples[i].at;
            if (heated < kBurstMin || heated >= kWindow) continue;
            std::size_t peak = i;
            double outdoor = 0;
            int n = 0;
            for (std::size_t k = i; k < samples.size(); ++k) {
                if (k > i && samples[k].at - samples[k - 1].at > kMaxGap) break;
                if (k >= off && (samples[k].heating || samples[k].at - samples[off].at > kBurstAfter)) break;
                if (samples[k].temperature > samples[peak].temperature) peak = k;
                if (samples[k].outdoor) { outdoor += *samples[k].outdoor; ++n; }
            }
            const double rise = samples[peak].temperature - samples[i].temperature;
            if (n == 0 || rise < 0.2) continue;  // readings in 0.1 steps: too little to tell
            const double span = duration<double, std::ratio<3600>>(samples[peak].at - samples[i].at).count();
            const double h = duration<double, std::ratio<3600>>(heated).count();
            const double mean = samples[i].temperature + rise / 2;
            bursts.push_back((rise + m.loss * (mean - outdoor / n) * span) / h);
        }
        m.heatingBursts = static_cast<int>(bursts.size());
        if (m.heatingBursts >= 3) m.gain = median(bursts);
    }

    // Coasts: from each switch-off, up to kCoastSpan without heat (at least kCoastMin, no gaps).
    std::vector<double> coasts;
    for (std::size_t i = 1; i < samples.size(); ++i) {
        if (!samples[i - 1].heating || samples[i].heating || samples[i].at - samples[i - 1].at > kMaxGap) continue;
        std::size_t j = i;
        double outdoor = 0;
        int n = 0;
        for (std::size_t k = i; k < samples.size(); ++k) {
            if (samples[k].heating || (k > i && samples[k].at - samples[k - 1].at > kMaxGap) ||
                samples[k].at - samples[i].at > kCoastSpan) {
                break;
            }
            j = k;
            if (samples[k].outdoor) { outdoor += *samples[k].outdoor; ++n; }
        }
        const double h = duration<double, std::ratio<3600>>(samples[j].at - samples[i].at).count();
        if (n == 0 || samples[j].at - samples[i].at < kCoastMin) continue;
        outdoor /= n;
        const double t0 = samples[i].temperature, t1 = samples[j].temperature;
        // Warmer at the end: heat from elsewhere (people, sun) - says nothing about the loss, as above.
        if (t0 - outdoor < kMinIndoorOutdoorGap || t1 > t0 || t1 <= outdoor) continue;
        coasts.push_back(-std::log((t1 - outdoor) / (t0 - outdoor)) / h);
    }
    m.coasts = static_cast<int>(coasts.size());
    m.coastLoss = coasts.empty() ? 0.0 : median(coasts);
    return m;
}

double coastFactor(double hours, double loss, std::optional<double> early, double since) {
    const double span = duration<double, std::ratio<3600>>(kCoastSpan).count();
    const double fast = std::clamp(span - since, 0.0, std::max(hours, 0.0));
    const double exponent = early.value_or(loss) * fast + loss * std::max(hours - fast, 0.0);
    return std::exp(-std::min(exponent, 50.0));
}

double estimateTemperature(const ThermalModel& m, double last, Instant lastAt, Instant now,
                           const std::vector<std::pair<Instant, Instant>>& heating, double outdoor) {
    return estimateTemperature(m, last, lastAt, now, heating, std::vector<std::pair<Instant, double>>{{lastAt, outdoor}});
}

double estimateTemperature(const ThermalModel& m, double last, Instant lastAt, Instant now,
                           const std::vector<std::pair<Instant, Instant>>& heating,
                           const std::vector<std::pair<Instant, double>>& outdoor) {
    double t = last;
    std::size_t o = 0;
    for (Instant at = lastAt; at < now; at += std::chrono::minutes{1}) {
        while (o + 1 < outdoor.size() && outdoor[o + 1].first <= at) ++o;
        const double out = outdoor.empty() ? t : outdoor[o].second;
        const bool on = std::any_of(heating.begin(), heating.end(), [&](const auto& s) { return at >= s.first && at < s.second; });
        t += ((on ? m.gain : 0.0) - m.loss * (t - out)) / 60.0;
    }
    return t;
}

WarmupEstimate estimateWarmup(const ThermalModel& m, double from, double target, double outdoor) {
    if (from >= target) return {minutes{0}, true};
    double hoursNeeded;
    bool reachable = true;
    if (m.loss <= 1e-6) {
        hoursNeeded = (target - from) / m.gain;
    } else {
        const double equilibrium = outdoor + m.gain / m.loss;  // where full heat levels off
        if (equilibrium <= target + 0.3) {
            reachable = false;
            hoursNeeded = duration<double, std::ratio<3600>>(kCap).count();
        } else {
            hoursNeeded = std::log((equilibrium - from) / (equilibrium - target)) / m.loss;
        }
    }
    auto d = duration_cast<minutes>(duration<double, std::ratio<3600>>(hoursNeeded * 1.25)) + minutes{30};
    if (d > kCap) {
        d = kCap;
        reachable = reachable && hoursNeeded * 1.25 <= 48;
    }
    return {d, reachable};
}

}  // namespace hb
