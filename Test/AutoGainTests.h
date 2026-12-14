#pragma once
// AUTO GAIN (1.2.0) tests. Included by Main.cpp after its helpers (Buf, run, makeProc, setParam, ...).
//   AutoEQTest agrender <in.wav> <out.wav> <curve.csv> [param=value ...] [autogain=0]
//     latency-compensated render (like `render`) that also writes the makeup per 10 ms and the in/out
//     short-term loudness (3 s) to a CSV, for the gain-curve plots.

// ── Loudness (ITU BS.1770 / EBU R128), independent of the plugin's own meter ──
namespace lufs
{
struct KW
{
    double b[2][3], a[2][3];
    explicit KW (double fs)
    {
        const double pi = juce::MathConstants<double>::pi;
        double K = std::tan (pi * 1681.974450955533 / fs), Vh = std::pow (10.0, 3.999843853973347 / 20.0), Vb = std::pow (Vh, 0.4996667741545416), Q = 0.7071752369554196;
        double a0 = 1.0 + K / Q + K * K;
        b[0][0] = (Vh + Vb * K / Q + K * K) / a0; b[0][1] = 2.0 * (K * K - Vh) / a0; b[0][2] = (Vh - Vb * K / Q + K * K) / a0;
        a[0][1] = 2.0 * (K * K - 1.0) / a0; a[0][2] = (1.0 - K / Q + K * K) / a0;
        K = std::tan (pi * 38.13547087602444 / fs); Q = 0.5003270373238773; a0 = 1.0 + K / Q + K * K;
        b[1][0] = 1.0; b[1][1] = -2.0; b[1][2] = 1.0;
        a[1][1] = 2.0 * (K * K - 1.0) / a0; a[1][2] = (1.0 - K / Q + K * K) / a0;
    }
};
// K-weighted power per sample (channels summed).
static std::vector<double> kPower (const Buf& x, double fs = SR)
{
    KW k (fs);
    std::vector<double> p ((size_t) x.getNumSamples(), 0.0);
    for (int c = 0; c < juce::jmin (2, x.getNumChannels()); ++c)
    {
        double z[2][2] {};
        for (int i = 0; i < x.getNumSamples(); ++i)
        {
            double v = x.getSample (c, i);
            for (int s = 0; s < 2; ++s)
            {
                const double y = k.b[s][0] * v + z[s][0];
                z[s][0] = k.b[s][1] * v - k.a[s][1] * y + z[s][1];
                z[s][1] = k.b[s][2] * v - k.a[s][2] * y;
                v = y;
            }
            p[(size_t) i] += v * v;
        }
    }
    return p;
}
static double toLufs (double pw) { return -0.691 + 10.0 * std::log10 (juce::jmax (1.0e-20, pw)); }
// Integrated loudness of [from, to) (gated: -70 LUFS absolute, -10 LU relative; 400 ms blocks, 75 % overlap).
static double integrated (const std::vector<double>& p, int from, int to, double fs = SR)
{
    const int blk = (int) (0.4 * fs), hop = blk / 4;
    std::vector<double> z;
    for (int s = from; s + blk <= to; s += hop)
    {
        double e = 0; for (int i = s; i < s + blk; ++i) e += p[(size_t) i];
        z.push_back (e / blk);
    }
    auto gatedMean = [&] (double thr) { double e = 0; int n = 0; for (double v : z) if (v > thr) { e += v; ++n; } return n > 0 ? e / n : 1.0e-20; };
    const double absThr = std::pow (10.0, (-70.0 + 0.691) / 10.0);
    const double rel = gatedMean (absThr) * 0.1;
    return toLufs (gatedMean (juce::jmax (absThr, rel)));
}
// Short-term loudness (window `win` s) ending at each 10 ms step.
static std::vector<double> shortTerm (const std::vector<double>& p, double win = 3.0, double fs = SR)
{
    const int w = (int) (win * fs), step = (int) (0.01 * fs);
    std::vector<double> o;
    double e = 0; int iPrev = 0;
    std::vector<double> cs (p.size() + 1, 0.0);
    for (size_t i = 0; i < p.size(); ++i) cs[i + 1] = cs[i] + p[i];
    for (int i = step; i <= (int) p.size(); i += step)
    {
        const int a = juce::jmax (0, i - w);
        o.push_back (toLufs ((cs[(size_t) i] - cs[(size_t) a]) / juce::jmax (1, i - a)));
    }
    juce::ignoreUnused (e, iPrev);
    return o;
}
}

// Run with the makeup recorded per block (dB).
static Buf runCurve (APP& p, const Buf& in, std::vector<float>& curve, const Buf* sc = nullptr, std::function<void (int)> atPos = nullptr)
{
    curve.clear();
    return run (p, in, sc, nullptr, [&] (int pos) { if (atPos) atPos (pos); curve.push_back (p.autoGain.currentDb()); });
}

// Latency-aligned output vs input loudness, over the last `lastSecs`.
static double luDiff (const Buf& in, const Buf& out, int L, double lastSecs)
{
    const int n = in.getNumSamples();
    const int from = n - (int) (lastSecs * SR);
    Buf o (2, n); o.clear();
    for (int c = 0; c < 2; ++c) o.copyFrom (c, 0, out, c, L, n - L);
    const auto pi = lufs::kPower (in), po = lufs::kPower (o);
    return lufs::integrated (po, from, n - L) - lufs::integrated (pi, from, n - L);
}

static void autoGainTests (const juce::File& dir)
{
    std::printf ("\n== AUTO GAIN (1.2.0) ==\n");
    const double secs = 16.0;
    const auto rn = resonantNoise (secs, { 720.0, 2100.0, 5200.0 });
    const auto dl = drumLoop (secs);
    const auto voc = vocalish (secs);
    const auto pad = pinkNoise (secs, SR, 5);

    struct Case { const char* name; const Buf* in; std::function<void (APP&)> set; const Buf* sc = nullptr; };
    const std::vector<Case> cases {
        { "AUTO default, resonant noise",     &rn,  nullptr },
        { "AUTO DEPTH 100, resonant noise",   &rn,  [] (APP& p) { setParam (p, "depth", 100.0f); } },
        { "AUTO default, drum loop",          &dl,  nullptr },
        { "AUTO DEPTH 100, drum loop",        &dl,  [] (APP& p) { setParam (p, "depth", 100.0f); } },
        { "SPACE 100 %, pad + vocal sidechain", &pad, [] (APP& p) { setMode (p, 2); setParam (p, "amount", 100.0f); }, &voc },
        { "EQ cuts (-9 low shelf, -6 bell)",  &pad, [] (APP& p) { setMode (p, 1); setParam (p, APP::bandId (1, "Gain"), -9.0f); setParam (p, APP::bandId (3, "Gain"), -6.0f); } },
        { "EQ boosts (+6 high shelf, +6 bell)", &pad, [] (APP& p) { setMode (p, 1); setParam (p, APP::bandId (6, "Gain"), 6.0f); setParam (p, APP::bandId (4, "Gain"), 6.0f); } },
        { "AUTO + EQ + SPACE",                &dl,  [] (APP& p) { setCombo (p, 7); setParam (p, "depth", 80.0f); setParam (p, APP::bandId (1, "Gain"), -4.0f); }, &voc },
        { "AUTO, MIX 50 %",                   &rn,  [] (APP& p) { setParam (p, "depth", 100.0f); setParam (p, "mix", 50.0f); } },
    };
    bool allMatch = true;
    for (auto& cs : cases)
    {
        auto off = makeProc (true); off->autoGain.testOff = true;
        auto on = makeProc (true);
        if (cs.set) { cs.set (*off); cs.set (*on); }
        const int L = on->getLatencySamples();
        std::vector<float> curve;
        const auto o0 = run (*off, *cs.in, cs.sc);
        const auto o1 = runCurve (*on, *cs.in, curve, cs.sc);
        const double d0 = luDiff (*cs.in, o0, L, 8.0), d1 = luDiff (*cs.in, o1, L, 8.0);
        // settle: first block after which the makeup stays within 0.5 dB of its final value
        const float fin = curve.back();
        int settle = (int) curve.size();
        while (settle > 0 && std::abs (curve[(size_t) settle - 1] - fin) <= 0.5f) --settle;
        const double settleS = settle * (double) BS / SR;
        // ripple: makeup range over the last 8 s
        float lo = 99, hi = -99;
        for (size_t i = curve.size() - (size_t) (8.0 * SR / BS); i < curve.size(); ++i) { lo = juce::jmin (lo, curve[i]); hi = juce::jmax (hi, curve[i]); }
        std::printf ("  %-36s 1.1.0 %+5.2f LU -> 1.2.0 %+5.2f LU  (makeup %+5.2f dB, settles in %.1f s, ripple %.2f dB)\n",
                     cs.name, d0, d1, fin, settleS, hi - lo);
        const bool ok = std::abs (d1) <= 0.5 && settleS < 5.0 && hi - lo < 1.0;
        allMatch = allMatch && ok;
        if (! ok) std::printf ("    <-- outside +-0.5 LU / 5 s settle / 1 dB ripple\n");
    }
    check (allMatch, "output within +-0.5 LU of the input after it settles (AUTO, SPACE, EQ cuts + boosts, MIX), settles < 5 s, ripple < 1 dB");

    // DELTA: what was taken out, without makeup (and the makeup is held for when DELTA goes off)
    {
        auto p = makeProc (true); setParam (*p, "depth", 100.0f);
        run (*p, rn);
        const float before = p->autoGain.targetDb();
        setParam (*p, "delta", 1.0f);
        auto ref = makeProc (true); ref->autoGain.testOff = true; setParam (*ref, "depth", 100.0f); run (*ref, rn); setParam (*ref, "delta", 1.0f);
        const auto tail = resonantNoise (3.0, { 720.0, 2100.0, 5200.0 });
        const auto od = run (*p, tail), orf = run (*ref, tail);
        const int from = (int) (0.5 * SR);
        const double diff = maxDiffDb (od, orf, from);
        check (std::abs (p->autoGain.currentDb()) < 0.01f && diff < -60.0,
               "DELTA plays what was taken out with no makeup (makeup " + juce::String (p->autoGain.currentDb(), 2) + " dB, vs 1.1.0 DELTA " + juce::String (diff, 0) + " dB)");
        check (std::abs (p->autoGain.targetDb() - before) < 0.05f, "DELTA holds the measured makeup (" + juce::String (before, 2) + " -> " + juce::String (p->autoGain.targetDb(), 2) + " dB)");
        setParam (*p, "delta", 0.0f);
        run (*p, resonantNoise (1.0, { 720.0, 2100.0, 5200.0 }));
        check (std::abs (p->autoGain.currentDb() - before) < 0.5f, "DELTA off: back to the makeup within 1 s (" + juce::String (p->autoGain.currentDb(), 2) + " dB)");
    }

    // Everything switched off: bit-exact with 1.1.0 (gain exactly 1)
    {
        auto p = makeProc (true); setCombo (*p, 0);
        auto r = makeProc (true); r->autoGain.testOff = true; setCombo (*r, 0);
        check (identical (run (*p, pad), run (*r, pad)), "all sections off: output identical to 1.1.0 (no makeup at all)");
    }
    // DEPTH 0: next to nothing taken out, makeup stays within 0.05 dB
    {
        auto p = makeProc (true); setParam (*p, "depth", 0.0f);
        run (*p, rn);
        check (std::abs (p->autoGain.currentDb()) < 0.05f, "DEPTH 0: makeup " + juce::String (p->autoGain.currentDb(), 3) + " dB");
    }

    // Bypass stays exact: the input delayed by the latency, and the makeup is held through it
    {
        auto p = makeProc (true); setParam (*p, "depth", 100.0f);
        run (*p, rn);
        const float held = p->autoGain.currentDb();
        const auto x = pinkNoise (2.0, SR, 3);
        Buf o (2, x.getNumSamples()); juce::MidiBuffer m;
        for (int pos = 0; pos < x.getNumSamples(); pos += BS)
        {
            const int n = juce::jmin (BS, x.getNumSamples() - pos);
            Buf blk (4, n); blk.clear();
            for (int c = 0; c < 2; ++c) blk.copyFrom (c, 0, x, c, pos, n);
            p->processBlockBypassed (blk, m);
            for (int c = 0; c < 2; ++c) o.copyFrom (c, pos, blk, c, 0, n);
        }
        const int L = p->getLatencySamples();
        bool exact = true;
        for (int c = 0; c < 2; ++c)
            for (int i = L; i < x.getNumSamples(); ++i) exact = exact && o.getSample (c, i) == x.getSample (c, i - L);
        check (exact && p->autoGain.currentDb() == held, "bypass: bit-exact delayed input, makeup held (" + juce::String (held, 2) + " dB)");
    }

    // Silence / noise floor / tails: the makeup holds (doesn't creep up)
    {
        auto p = makeProc (true); setParam (*p, "depth", 100.0f);
        run (*p, rn);
        const float held = p->autoGain.currentDb();
        Buf quiet (2, (int) (20.0 * SR)); quiet.clear();
        const auto hiss = pinkNoise (10.0, SR, 9, 0.0003f);   // about -80 dBFS
        for (int c = 0; c < 2; ++c) quiet.copyFrom (c, (int) (10.0 * SR), hiss, c, 0, hiss.getNumSamples());
        run (*p, quiet);
        check (std::abs (p->autoGain.currentDb() - held) < 0.1f, "10 s silence + 10 s hiss at -80 dBFS: makeup held (" + juce::String (held, 2) + " -> " + juce::String (p->autoGain.currentDb(), 2) + " dB)");
        // a tail: the resonant noise fading out over 6 s
        auto fade = resonantNoise (6.0, { 720.0, 2100.0, 5200.0 });
        for (int i = 0; i < fade.getNumSamples(); ++i) for (int c = 0; c < 2; ++c) fade.setSample (c, i, fade.getSample (c, i) * (float) std::pow (10.0, -60.0 * i / fade.getNumSamples() / 20.0));
        run (*p, rn); const float h2 = p->autoGain.currentDb();
        run (*p, fade);
        check (std::abs (p->autoGain.currentDb() - h2) < 0.5f, "6 s fade-out (-60 dB): makeup moves " + juce::String (p->autoGain.currentDb() - h2, 2) + " dB");
    }

    // Quiet intro then a drop: no blast. Intro = the drum loop's hats only at -24 dB; drop = the full loop at 0 dB.
    {
        const int nI = (int) (8.0 * SR), nD = (int) (8.0 * SR);
        Buf song (2, nI + nD); song.clear();
        const auto intro = resonantNoise (8.0, { 720.0, 2100.0, 5200.0 });
        for (int c = 0; c < 2; ++c) { song.copyFrom (c, 0, intro, c, 0, nI); song.applyGain (c, 0, nI, 0.063f); song.copyFrom (c, nI, dl, c, 0, nD); }
        auto p = makeProc (true); setParam (*p, "depth", 100.0f);
        std::vector<float> curve;
        const auto o = runCurve (*p, song, curve);
        const int L = p->getLatencySamples();
        // 400 ms loudness of output vs input after the drop
        Buf oa (2, song.getNumSamples()); oa.clear();
        for (int c = 0; c < 2; ++c) oa.copyFrom (c, 0, o, c, L, song.getNumSamples() - L);
        const auto si = lufs::shortTerm (lufs::kPower (song), 0.4), so = lufs::shortTerm (lufs::kPower (oa), 0.4);
        double worst = -99;
        for (size_t i = (size_t) (nI / (0.01 * SR)); i < so.size() - (size_t) (L / (0.01 * SR)) - 1; ++i) worst = juce::jmax (worst, so[i] - si[i]);
        // 400 ms windows on drums swing either way (AUTO lets hits through uncut), so also: 3 s windows, and the makeup
        // never goes above where it ends up.
        const auto si3 = lufs::shortTerm (lufs::kPower (song), 3.0), so3 = lufs::shortTerm (lufs::kPower (oa), 3.0);
        double worst3 = -99;
        for (size_t i = (size_t) (nI / (0.01 * SR)); i < so3.size() - (size_t) (L / (0.01 * SR)) - 1; ++i) worst3 = juce::jmax (worst3, so3[i] - si3[i]);
        float peakAfter = -99;
        for (size_t i = (size_t) (nI / BS); i < curve.size(); ++i) peakAfter = juce::jmax (peakAfter, curve[i]);
        float maxStep = 0;
        for (size_t i = 1; i < curve.size(); ++i) maxStep = juce::jmax (maxStep, std::abs (curve[i] - curve[i - 1]));
        const float atDrop = curve[(size_t) (nI / BS)];
        std::printf ("  intro makeup %+.2f dB, at the drop %+.2f dB, after %+.2f dB; output louder than input by at most %.2f LU (400 ms) after the drop\n",
                     curve[(size_t) (nI / BS) - 10], atDrop, curve.back(), worst);
        std::printf ("  largest makeup change per 256-sample block: %.3f dB\n", maxStep);
        std::printf ("  3 s windows: output over input by at most %.2f LU; highest makeup after the drop %+.2f dB (ends at %+.2f)\n", worst3, peakAfter, curve.back());
        check (worst3 < 0.75 && peakAfter <= curve.back() + 0.5f, "quiet intro -> drop: no blast (3 s: at most " + juce::String (worst3, 2) + " LU over the input; makeup never overshoots)");
        check (maxStep < 0.1f, "makeup moves smoothly (max " + juce::String (maxStep, 3) + " dB per block)");
        juce::FileOutputStream f (dir.getChildFile ("sounds/autogain-intro-drop-curve.csv"));
        f.setPosition (0); f.truncate();
        f << "time_s,makeup_db\n";
        for (size_t i = 0; i < curve.size(); ++i) f << juce::String (i * BS / SR, 3) << "," << juce::String (curve[i], 3) << "\n";
        writeWav (dir.getChildFile ("sounds/autogain-intro-drop-in.wav"), song);
        writeWav (dir.getChildFile ("sounds/autogain-intro-drop-out.wav"), oa);
    }

    // Clamp: a huge EQ cut never gets more than +12 dB makeup
    {
        auto p = makeProc (true); setMode (*p, 1);
        for (int b = 1; b < 7; ++b) setParam (*p, APP::bandId (b, "Gain"), -24.0f);
        run (*p, pad);
        check (p->autoGain.currentDb() <= 12.0f + 1.0e-3f && p->autoGain.currentDb() > 11.0f, "clamped at +12 dB (" + juce::String (p->autoGain.currentDb(), 2) + " dB)");
    }

    // Clicks while the makeup moves: switching AUTO 0 -> 100 on steady tones (the makeup rises a few dB)
    {
        const auto s = sines (12.0, { 110.0, 165.0, 1200.0 }, 0.2f);
        auto p = makeProc (true); setParam (*p, "depth", 0.0f);
        const int at = (int) (3.0 * SR);
        std::vector<float> curve;
        auto o = runCurve (*p, s, curve, nullptr, [&] (int pos) { if (pos >= at && pos < at + BS) setParam (*p, "depth", 100.0f); });
        const int L = p->getLatencySamples();
        const double hf = hfPeakDb (o, at + L - 512, at + L + (int) (4.0 * SR));
        std::printf ("  DEPTH 0 -> 100 on tones: makeup %+.2f -> %+.2f dB, HF burst %.1f dB\n", curve[(size_t) (at / BS)], curve.back(), hf);
        check (hf < -60.0, "no click while the makeup moves (HF " + juce::String (hf, 1) + " dB)");
    }

    // Save / load: a reopened session starts at the saved makeup (no swell on the first play)
    {
        auto a = makeProc (true); setParam (*a, "depth", 100.0f);
        run (*a, rn);
        juce::MemoryBlock mb; a->getStateInformation (mb);
        auto b = makeProc (true);
        b->setStateInformation (mb.getData(), (int) mb.getSize());
        std::vector<float> curve;
        runCurve (*b, resonantNoise (2.0, { 720.0, 2100.0, 5200.0 }), curve);
        check (std::abs (curve[1] - a->autoGain.currentDb()) < 0.05f, "saved makeup restored at once (" + juce::String (a->autoGain.currentDb(), 2) + " -> " + juce::String (curve[1], 2) + " dB)");
        // an old (1.1.0) session has no makeup stored: it measures from 0 dB
        auto xml = juce::AudioProcessor::getXmlFromBinary (mb.getData(), (int) mb.getSize());
        xml->removeAttribute ("autoGainDb");
        juce::MemoryBlock old; juce::AudioProcessor::copyXmlToBinary (*xml, old);
        auto c = makeProc (true);
        c->setStateInformation (old.getData(), (int) old.getSize());
        std::vector<float> c2;
        runCurve (*c, rn, c2);
        check (std::abs (c2[1]) < 0.05f && std::abs (c2.back() - a->autoGain.currentDb()) < 0.5f,
               "1.1.0 session (no makeup saved): starts at 0 dB and gets the auto gain (" + juce::String (c2.back(), 2) + " dB)");
    }

    // Mono
    {
        auto p = std::make_unique<APP>(); setLic (*p, hz::LicenceInfo::pro);
        juce::AudioProcessor::BusesLayout lay; lay.inputBuses.add (juce::AudioChannelSet::mono()); lay.inputBuses.add (juce::AudioChannelSet::mono()); lay.outputBuses.add (juce::AudioChannelSet::mono());
        const bool okLayout = p->setBusesLayout (lay);
        p->setRateAndBufferSizeDetails (SR, BS); p->prepareToPlay (SR, BS); setParam (*p, "depth", 100.0f);
        Buf mono (1, rn.getNumSamples()); mono.copyFrom (0, 0, rn, 0, 0, rn.getNumSamples());
        Buf o (1, mono.getNumSamples()); juce::MidiBuffer m;
        for (int pos = 0; pos < mono.getNumSamples(); pos += BS)
        {
            const int n = juce::jmin (BS, mono.getNumSamples() - pos);
            Buf blk (2, n); blk.clear(); blk.copyFrom (0, 0, mono, 0, pos, n);   // ch 1 = the (silent) mono sidechain
            p->processBlock (blk, m);
            o.copyFrom (0, pos, blk, 0, 0, n);
        }
        Buf i2 (2, mono.getNumSamples()), o2 (2, mono.getNumSamples());
        for (int c = 0; c < 2; ++c) { i2.copyFrom (c, 0, mono, 0, 0, mono.getNumSamples()); o2.copyFrom (c, 0, o, 0, 0, mono.getNumSamples()); }
        const double d = luDiff (i2, o2, p->getLatencySamples(), 8.0);
        check (okLayout && std::abs (d) <= 0.5, "mono: within +-0.5 LU (" + juce::String (d, 2) + " LU)");
    }

    // CPU: auto gain cost
    {
        const auto in = pinkNoise (20.0);
        double rt[2] { 1.0e9, 1.0e9 };
        for (int rep = 0; rep < 3; ++rep)   // alternate, best of 3 (this Mac's load moves around)
            for (int k = 0; k < 2; ++k)
            {
                auto p = makeProc (true); p->autoGain.testOff = k == 0;
                run (*p, in);
                rt[k] = juce::jmin (rt[k], p->cpuSeconds / (p->cpuSamples / SR) * 100.0);
            }
        std::printf ("  CPU (AUTO, 48 kHz, 256 blocks): without auto gain %.2f %%, with %.2f %% of one core\n", rt[0], rt[1]);
        check (rt[1] < rt[0] * 1.15 + 0.1, "auto gain adds under 15 % CPU");
    }
}

// ── agrender: latency-compensated render + makeup curve (real material) ─────
static int agRender (int argc, char** argv)
{
    juce::AudioFormatManager fm; fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> r (fm.createReaderFor (juce::File (juce::String (argv[2]))));
    if (! r) { std::printf ("can't read %s\n", argv[2]); return 1; }
    const double fs = r->sampleRate;
    Buf in (2, (int) r->lengthInSamples);
    r->read (&in, 0, (int) r->lengthInSamples, 0, true, true);
    if (r->numChannels == 1) in.copyFrom (1, 0, in, 0, 0, in.getNumSamples());
    bool ag = true;
    std::vector<std::pair<juce::String, float>> params;
    for (int a = 5; a < argc; ++a)
    {
        const juce::String s (argv[a]);
        const auto k = s.upToFirstOccurrenceOf ("=", false, false);
        const float v = s.fromFirstOccurrenceOf ("=", false, false).getFloatValue();
        if (k == "autogain") ag = v > 0.5f; else params.push_back ({ k, v });
    }
    auto p = makeProc (true, fs, 512, false);
    p->autoGain.testOff = ! ag;
    for (auto& [k, v] : params) { if (k == "mode") setMode (*p, (int) v); else setParam (*p, k, v); }
    const int L = p->getLatencySamples();
    Buf padded (2, in.getNumSamples() + L); padded.clear();
    for (int c = 0; c < 2; ++c) padded.copyFrom (c, 0, in, c, 0, in.getNumSamples());
    std::vector<float> curve; std::vector<int> at;
    auto out = run (*p, padded, nullptr, [] (int) { return 512; }, [&] (int pos) { curve.push_back (p->autoGain.currentDb()); at.push_back (pos); });
    Buf trimmed (2, in.getNumSamples());
    for (int c = 0; c < 2; ++c) trimmed.copyFrom (c, 0, out, c, L, in.getNumSamples());
    {
        // 32-bit float: the makeup can take a hot input over 0 dBFS (fine inside a DAW); 24-bit would clip it here
        const juce::File of { juce::String (argv[3]) };
        of.deleteFile();
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::AudioFormatWriter> w (wav.createWriterFor (new juce::FileOutputStream (of), fs, 2, 32, {}, 0));
        if (w) w->writeFromAudioSampleBuffer (trimmed, 0, trimmed.getNumSamples());
    }
    const auto si = lufs::shortTerm (lufs::kPower (in, fs), 3.0, fs), so = lufs::shortTerm (lufs::kPower (trimmed, fs), 3.0, fs);
    juce::FileOutputStream f { juce::File (juce::String (argv[4])) };
    f.setPosition (0); f.truncate();
    f << "time_s,makeup_db,in_st_lufs,out_st_lufs\n";
    for (size_t i = 0; i < si.size(); ++i)
    {
        const double t = (i + 1) * 0.01;
        // makeup applied to the output sample heard at t (it was applied L samples later in the stream)
        const int pos = (int) (t * fs) + L;
        size_t j = 0; while (j + 1 < at.size() && at[j + 1] <= pos) ++j;
        f << juce::String (t, 2) << "," << juce::String (curve[j], 3) << "," << juce::String (si[i], 2) << "," << juce::String (so[i], 2) << "\n";
    }
    const auto pi = lufs::kPower (in, fs), po = lufs::kPower (trimmed, fs);
    std::printf ("peak in %.2f dBFS, out %.2f dBFS\n", db (in.getMagnitude (0, in.getNumSamples())), db (trimmed.getMagnitude (0, trimmed.getNumSamples())));
    std::printf ("in %.2f LUFS, out %.2f LUFS (diff %+.2f LU), final makeup %+.2f dB, cpu %.2f%%\n",
                 lufs::integrated (pi, 0, in.getNumSamples(), fs), lufs::integrated (po, 0, in.getNumSamples(), fs),
                 lufs::integrated (po, 0, in.getNumSamples(), fs) - lufs::integrated (pi, 0, in.getNumSamples(), fs),
                 curve.back(), p->cpuSeconds / (p->cpuSamples / fs) * 100.0);
    return 0;
}

// ── agshot: the guide picture for AUTO GAIN (licensed, no e-mail on screen, after a drum loop) ──
//   AutoEQTest agshot <out.png>
static int agShot (const juce::String& path)
{
    auto p = std::make_unique<APP>();
    { hz::LicenceInfo li; li.kind = hz::LicenceInfo::pro; p->setLicenceInfo (li); }
    p->setRateAndBufferSizeDetails (SR, BS); p->prepareToPlay (SR, BS);
    setParam (*p, "depth", 80.0f);
    const auto in = drumLoop (6.0);
    run (*p, in);
    std::unique_ptr<juce::AudioProcessorEditor> ed (p->createEditor());
    if (auto* t = dynamic_cast<juce::Timer*> (ed.get())) for (int i = 0; i < 25; ++i) t->timerCallback();
    // The OUTPUT section only, at 4x (sharp at the guide's 520 px on retina screens)
    auto img = ed->createComponentSnapshot ({ 740, 440, 260, 190 }, true, 4.0f);
    juce::FileOutputStream fo { juce::File (path) };
    fo.setPosition (0); fo.truncate();
    juce::PNGImageFormat().writeImageToStream (img, fo);
    std::printf ("%s (auto gain %+.1f dB)\n", path.toRawUTF8(), p->autoGain.currentDb());
    return 0;
}
