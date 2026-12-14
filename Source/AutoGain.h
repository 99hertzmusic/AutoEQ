#pragma once
// AutoEQ auto gain (1.2.0, 14 Dec 2026): the output plays at the same loudness as the input, whatever AUTO, EQ and
// SPACE take out (or add). Always on, no switch: the OUTPUT dial stays as a trim on top.
//
//  - Measures: K-weighted power (ITU BS.1770 filters) of the input (delayed by the latency, so it lines up) and of
//    the processed output BEFORE the makeup (open loop: the makeup never measures itself, so it can't fight itself).
//  - 100 ms chunks. Both are averaged the same way (exponential, 3 s; a plain running mean for the first 3 s
//    after a fresh insert, so it lands fast). Makeup target = input / output, clamped to +-12 dB.
//    Because both sides are averaged the same way, the music's own dynamics cancel out: a drop raises both.
//  - Frozen (holds its value) when the input is quiet: under -60 LUFS momentary (silence, noise floor), or more
//    than 20 dB under its recent level (reverb tails, fade-outs, a hushed breakdown). Also frozen while DELTA
//    is on (the output is then what was taken out) and while everything is switched off.
//  - The gain itself glides per sample (one-pole: up 0.6 s, down 0.25 s, so a change never overshoots into a
//    blast; 30 ms when it lets go for DELTA / all off): no zipper, no
//    clicks, no latency. DELTA plays what was taken out WITHOUT the makeup.
//  - The last makeup is saved with the session, so a reopened project starts level-matched (no swell on play).
#include <array>
#include <atomic>
#include <cmath>
#include <algorithm>

namespace aeq
{
class AutoGain
{
public:
    static constexpr float maxDb = 12.0f;

    void prepare (double sampleRate)
    {
        sr = sampleRate;
        designKWeighting();
        for (auto& f : kIn) f.clear();
        for (auto& f : kOut) f.clear();
        chunkLen = std::max (1, (int) std::lround (0.1 * sr));
        chunkPos = 0; accIn = accOut = 0.0;
        aEst = 1.0 - std::exp (-0.1 / estTau);
        aGate = 1.0 - std::exp (-0.1 / gateFallTau);
        cUp   = (float) (1.0 - std::exp (-1.0 / (glideUpTau * sr)));
        cDown = (float) (1.0 - std::exp (-1.0 / (glideDownTau * sr)));
        cFast = (float) (1.0 - std::exp (-1.0 / (0.03 * sr)));
        // The estimate and the gain are kept across prepare (hosts call it on transport / buffer changes):
        // a new prepare must not start every playback from 0 dB and swell up.
    }

    // Back to nothing measured, 0 dB (a fresh insert).
    void reset()
    {
        count = 0; seeded = false; lin = lout = 0.0; gateRef = 0.0; mom[0] = mom[1] = mom[2] = mom[3] = 0.0; momPos = 0;
        targetLin = gain = 1.0f; targetDbNow = 0.0f;
        display.store (0.0f);
    }

    // Start from a saved makeup (session load). Any thread; picked up by the audio thread.
    void seed (float db) { pendingSeed.store (std::clamp (db, -maxDb, maxDb)); }

    // in:  the input, lined up with out (nc channels, n samples).
    // out: the processed output before the OUTPUT trim; the makeup is applied to it in place.
    // active: something is switched on and DELTA is off (else: hold the estimate, let the gain go to 0 dB).
    void process (const float* const* in, float* const* out, int nc, int n, bool active)
    {
       #if AUTOEQ_TEST
        if (testOff) return;   // tests of the 1.1.0 DSP shape (cuts, carve) measure without the makeup
       #endif
        if (const float s = pendingSeed.exchange (noSeed); s != noSeed)
        {
            seeded = true; seedDb = s;
            count = 0; lin = lout = 0.0;
            targetDbNow = s; targetLin = gain = dbToLin (s);
        }
        int i = 0;
        while (i < n)
        {
            // (read per chunk, so a new target lands on the same sample whatever the host's block size)
            const float tgt = active ? targetLin : 1.0f;
            // up slower than down: a level change never overshoots into a blast
            const float c = ! active ? cFast : (tgt > gain ? cUp : cDown);
            const int todo = std::min (n - i, chunkLen - chunkPos);
            // Measure (K-weighted power of input and of the pre-makeup output)
            for (int ch = 0; ch < nc; ++ch)
            {
                const float* x = in[ch] + i;
                const float* y = out[ch] + i;
                auto& fi = kIn[(size_t) ch]; auto& fo = kOut[(size_t) ch];
                double si = 0.0, so = 0.0;
                for (int k = 0; k < todo; ++k)
                {
                    const double a = fi.run (x[k], s1, s2), b = fo.run (y[k], s1, s2);
                    si += a * a; so += b * b;
                }
                accIn += si; accOut += so;
            }
            // Apply (per-sample glide)
            if (! (gain == 1.0f && tgt == 1.0f))
            {
                for (int k = 0; k < todo; ++k)
                {
                    gain += c * (tgt - gain);
                    for (int ch = 0; ch < nc; ++ch) out[ch][i + k] *= gain;
                }
                if (std::abs (gain - tgt) < 1.0e-6f) gain = tgt;
            }
            chunkPos += todo; i += todo;
            if (chunkPos >= chunkLen)
            {
                endChunk (accIn / chunkLen, accOut / chunkLen, active);
                accIn = accOut = 0.0; chunkPos = 0;
            }
        }
        display.store (linToDb (gain));
    }

    float currentDb() const { return display.load(); }   // what is applied now (UI, state)
    float targetDb() const { return targetDbNow; }      // audio thread / tests
   #if AUTOEQ_TEST
    bool testOff = false;
   #endif

private:
    struct Biquad
    {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    };
    struct KFilter   // two biquads in series (shelf, high-pass), transposed direct form II
    {
        double z[4] {};
        void clear() { std::fill (z, z + 4, 0.0); }
        double run (float xf, const Biquad& p, const Biquad& q)
        {
            const double x = xf;
            const double y = p.b0 * x + z[0];
            z[0] = p.b1 * x - p.a1 * y + z[1];
            z[1] = p.b2 * x - p.a2 * y;
            const double w = q.b0 * y + z[2];
            z[2] = q.b1 * y - q.a1 * w + z[3];
            z[3] = q.b2 * y - q.a2 * w;
            return w;
        }
    };

    static float dbToLin (float db) { return std::pow (10.0f, db * 0.05f); }
    static float linToDb (float g)  { return 20.0f * std::log10 (std::max (g, 1.0e-6f)); }

    // BS.1770 K-weighting at any sample rate (the same analogue prototypes libebur128 uses).
    void designKWeighting()
    {
        const double pi = 3.14159265358979323846;
        {
            const double f0 = 1681.974450955533, G = 3.999843853973347, Q = 0.7071752369554196;
            const double K = std::tan (pi * f0 / sr), Vh = std::pow (10.0, G / 20.0), Vb = std::pow (Vh, 0.4996667741545416);
            const double a0 = 1.0 + K / Q + K * K;
            s1.b0 = (Vh + Vb * K / Q + K * K) / a0; s1.b1 = 2.0 * (K * K - Vh) / a0; s1.b2 = (Vh - Vb * K / Q + K * K) / a0;
            s1.a1 = 2.0 * (K * K - 1.0) / a0;       s1.a2 = (1.0 - K / Q + K * K) / a0;
        }
        {
            const double f0 = 38.13547087602444, Q = 0.5003270373238773;
            const double K = std::tan (pi * f0 / sr), a0 = 1.0 + K / Q + K * K;
            s2.b0 = 1.0; s2.b1 = -2.0; s2.b2 = 1.0;
            s2.a1 = 2.0 * (K * K - 1.0) / a0; s2.a2 = (1.0 - K / Q + K * K) / a0;
        }
    }

    void endChunk (double pIn, double pOut, bool active)
    {
        mom[momPos] = pIn; momPos = (momPos + 1) & 3;
        const double momIn = 0.25 * (mom[0] + mom[1] + mom[2] + mom[3]);
        // Recent level for the relative gate: follows rises at once, falls slowly (8 s).
        gateRef = momIn > gateRef ? momIn : gateRef + aGate * (momIn - gateRef);

        const bool loudEnough = momIn > absGatePow && momIn > gateRef * relGate;
        if (! active || ! loudEnough) return;   // hold
        if (count == 0 && seeded)
        {
            // From a saved session: start the averages where the saved makeup says, then keep measuring.
            lin = pIn; lout = pIn / std::pow (10.0, seedDb / 10.0);
            count = warmChunks;
        }
        ++count;
        const double a = std::max (aEst, 1.0 / (double) count);   // running mean first, then exponential
        lin += a * (pIn - lin);
        lout += a * (pOut - lout);
        if (lout > 1.0e-14 && lin > 1.0e-14)
        {
            targetDbNow = std::clamp ((float) (10.0 * std::log10 (lin / lout)), -maxDb, maxDb);
            targetLin = dbToLin (targetDbNow);
        }
    }

    static constexpr double estTau = 3.0, gateFallTau = 8.0, glideUpTau = 0.6, glideDownTau = 0.25;
    static constexpr int warmChunks = 30;                    // = estTau in chunks
    static constexpr double absGatePow = 1.17e-6;            // -60 LUFS (K-weighted, channels summed)
    static constexpr double relGate = 0.01;                  // 20 dB under the recent level
    static constexpr float noSeed = -1000.0f;

    double sr = 48000.0;
    Biquad s1, s2;
    std::array<KFilter, 2> kIn, kOut;
    int chunkLen = 4800, chunkPos = 0;
    double accIn = 0.0, accOut = 0.0;
    double aEst = 0.06, aGate = 0.01;
    double lin = 0.0, lout = 0.0, gateRef = 0.0;
    double mom[4] {};
    int momPos = 0;
    long long count = 0;
    bool seeded = false; float seedDb = 0.0f;
    float targetLin = 1.0f, gain = 1.0f, targetDbNow = 0.0f;
    float cUp = 1.0e-4f, cDown = 1.0e-4f, cFast = 1.0e-3f;
    std::atomic<float> display { 0.0f };
    std::atomic<float> pendingSeed { noSeed };
};
} // namespace aeq
