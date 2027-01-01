#include "Engine.h"

#include "Dsp/MathConstants.h"

#include <algorithm>
#include <cmath>

namespace vcab::shift
{

namespace
{
constexpr double kHopSeconds = 0.005;
constexpr double kUnvoicedSeconds = 0.005;
constexpr double kFadeSeconds = 0.010;      // 有声と無声のつなぎ、チャンネルの切り替え
constexpr double kLowFadeSeconds = 0.005;   // 遅延 0 のモードの、有声と無声のつなぎ（10ms だと、出だしで元の高さが残る時間が延びる）
constexpr double kLifterSeconds = 0.0025;   // 有声の補正の包絡（周期の半分と短いほう）
constexpr double kLifterUnvoicedSeconds = 0.0012;
constexpr double kLowestPitch = 40.0, kHighestPitch = 1000.0;
constexpr double kTargetLowRate = 16000.0;  // F4 まで追いかけるため、約 16kHz に落とす
constexpr float kSilentDb = -60.0f, kBelowPeakDb = 40.0f, kPeakDecayDbPerSec = 20.0f;
// 有声・無声の手がかり（周期性以外）。log10 の倍率で、どれも ±1（10 倍）まで
constexpr float kCueLowLo = 80.0f, kCueLowHi = 1000.0f, kCueHighLo = 3000.0f; // 低域と高域（高域の上は、落とした音の 0.4 倍）
constexpr float kCueTiltCentre = -7.5f, kCueTiltSlope = 0.08f; // 高域/低域が -20dB で +1、+5dB で -1
constexpr float kCueQuietDb = 40.0f, kCueQuietSlope = 0.1f;    // 最近の一番大きい音より 40dB 下から下げ始め、50dB 下で -1
constexpr float kCueRiseNone = 1.0f, kCueRiseFull = 5.0f;      // 有声に寄せる分は、音量が 2 フレーム前から上がっているときだけ（1dB で 0、5dB で全部）
constexpr double kChannelSwitchSeconds = 2.0;
constexpr float kChannelSwitchRatio = 3.98f; // 6dB（パワー）
} // namespace

void Engine::prepare (double sampleRate, int maxBlockSize)
{
    fs = sampleRate;

    const int tMaxAbs = static_cast<int> (std::ceil (fs / kLowestPitch));
    const int64_t r = Fft::nextPow2 (static_cast<int> (fs * 1.0 + maxBlockSize));
    xRing.assign (static_cast<size_t> (r), 0.0f);
    xMask = r - 1;
    accVoiced.assign (static_cast<size_t> (r), 0.0f);
    accUnvoiced.assign (static_cast<size_t> (r), 0.0f);
    accMask = r - 1;

    decim = std::max (1, static_cast<int> (std::lround (fs / kTargetLowRate)));
    fsd = fs / decim;
    // 低域通過（窓をかけた sinc、約 0.42 × 落とした後の標本化周波数で切る）
    const int taps = 16 * decim + 1;
    lpDelay = (taps - 1) / 2;
    lowpass.resize (static_cast<size_t> (taps));
    const double fc = 0.42 * fsd / fs;
    double sum = 0.0;
    for (int i = 0; i < taps; ++i)
    {
        const double m = i - lpDelay;
        const double s = m == 0 ? 2.0 * fc : std::sin (2.0 * kPi * fc * m) / (kPi * m);
        const double w = 0.5 - 0.5 * std::cos (2.0 * kPi * (i + 1) / (taps + 1));
        lowpass[static_cast<size_t> (i)] = static_cast<float> (s * w);
        sum += s * w;
    }
    for (auto& c : lowpass)
        c = static_cast<float> (c / sum);
    // xRing と同じく、1 秒に 1 ブロックの分を足す（足さないと、約 1 秒を超えるブロックで、フレームを作る前に落とした音が上書きされる）
    const int64_t dr = Fft::nextPow2 (static_cast<int> (fsd * 1.0) + maxBlockSize / decim + 1);
    dRing.assign (static_cast<size_t> (dr), 0.0f);
    dMask = dr - 1;

    detector.prepare (static_cast<float> (fsd), static_cast<float> (kLowestPitch), static_cast<float> (kHighestPitch),
                      standardLookahead(), tuning.octaveJump);
    detector.setFirstPeriod (tuning.firstMargin, tuning.firstLimit);
    hop = static_cast<int> (std::lround (kHopSeconds * fs));
    tracker.prepare (static_cast<float> (fsd), static_cast<float> (hop / fs));
    scratch.assign (static_cast<size_t> (std::max (2 * (static_cast<int> (std::ceil (fsd / kLowestPitch)) + 4) + 2,
                                                   tracker.windowLength()) + 8), 0.0f);
    {
        const int n = Fft::nextPow2 (static_cast<int> (scratch.size()));
        cueFft.prepare (n);
        cueBuf.assign (static_cast<size_t> (n), {});
        cueWindow.assign (scratch.size(), 0.0f);
        repairWin.assign (scratch.size(), 0.0f);
    }
    repair.setTuning (tuning.repair);
    repair.prepare (fsd, static_cast<int> (scratch.size()));
    frames.assign (kFrameRing, Frame {});
    marks.assign (kMarkRing, Mark {});

    lifterMax = static_cast<int> (std::lround (kLifterSeconds * fs));
    lifterUnvoiced = static_cast<int> (std::lround (kLifterUnvoicedSeconds * fs));
    const int maxHalfIn = static_cast<int> (std::ceil (1.6 * tMaxAbs)) + 2;
    const int maxHalfOut = tMaxAbs + 2;
    grain.prepare (fs, maxHalfIn, maxHalfOut, lifterMax);
    seg.assign (static_cast<size_t> (2 * maxHalfIn + 3), 0.0f);
    grainOut.assign (static_cast<size_t> (2 * maxHalfOut + 1), 0.0f);
    corr.assign (static_cast<size_t> (4 * tMaxAbs + 8), 0.0f);
    mono.assign (static_cast<size_t> (std::max (1, maxBlockSize)), 0.0f);
    eqVoiced.prepare (fs, 5, { kEqBandwidthF0, kEqBandwidthFormant, kEqBandwidthFormant, kEqBandwidthFormant, kEqBandwidthFormant }, kEqShelfVoiced);
    eqUnvoiced.prepare (fs, 4, { kEqBandwidthFormant, kEqBandwidthFormant, kEqBandwidthFormant, kEqBandwidthFormant, kEqBandwidthFormant }, kEqShelfUnvoiced);
    prepareLowLatency();

    configured = false;
    configure();
}

void Engine::setSettings (const Settings& s)
{
    const bool structural = ! configured
                            || s.pitchMin != settings.pitchMin
                            || s.pitchMax != settings.pitchMax
                            || s.latencyMode != settings.latencyMode;
    settings = s;
    if (structural)
        configure();
}

void Engine::configure()
{
    tMax = static_cast<int> (std::ceil (fs / settings.pitchMin));
    lag = zeroLatency() ? 0 : standardLookahead();
    latency = zeroLatency() ? 0 : 2 * tMax + lag * hop;
    // 無声の断片: 伸縮後 ±U、元は ±U × 倍率（最大 4）。U (1 + 4) が遅延 2 × tMax に収まるようにする
    unvoicedStep = std::max (8, std::min (static_cast<int> (std::lround (kUnvoicedSeconds * fs)), static_cast<int> (0.4 * tMax)));
    fadeSamples = std::max (1, static_cast<int> (std::ceil ((zeroLatency() ? kLowFadeSeconds : kFadeSeconds) * fs)));

    detector.configure (settings.pitchMin, settings.pitchMax, lag);
    {
        const int wp = detector.windowLength();
        cueSize = Fft::nextPow2 (wp);
        for (int i = 0; i < wp; ++i)
            cueWindow[static_cast<size_t> (i)] = static_cast<float> (0.5 - 0.5 * std::cos (2.0 * kPi * (i + 0.5) / wp));
    }
    tracker.reset (WarpMap::separateAnchors (settings.anchor));

    std::fill (xRing.begin(), xRing.end(), 0.0f);
    std::fill (dRing.begin(), dRing.end(), 0.0f);
    std::fill (accVoiced.begin(), accVoiced.end(), 0.0f);
    std::fill (accUnvoiced.begin(), accUnvoiced.end(), 0.0f);
    inPos = 0;
    dCount = 0;
    frameCount = 0;
    rawCount = 0;
    nextFrameAt = hop;
    levelPeak = -120.0f;
    rawPeak = -120.0f;
    curvePitch = 0.0f;
    curveFormant = 0.0f;
    repair.reset();
    markCount = 0;
    markCursor = 0;
    outPos = -latency;
    // 有声の流れは、印ができるまで進まない。始まりをブロックの区切りによらない時刻（0）にしておく
    // （最初の印は入力が hop 標本届いたときにでき、そのとき出力はまだ 0 より前なので、0 から始めて取りこぼさない）
    nextVoiced = 0.0;
    nextUnvoiced = static_cast<double> (outPos);
    theta = 0.0f;
    voicedRun = false;
    tailMark = Mark {};
    for (auto& w : warps)
        w.valid = false;
    grain.forgetEnvelope();
    eqVoiced.reset();
    eqUnvoiced.reset();
    resetLowLatency();
    configured = true;
}

// EQ の狙い: 基音は出力の声の高さ（無声のフレームでは前の高さのまま）、F1〜F4 は動かした後の位置
void Engine::updateEqTargets (const Frame& f)
{
    const auto anchors = eqAnchors (settings, f.fm.f);
    // 有声の位置には、高さに応じた可変（4.2）で有声フォルマントが動いている分も入れる（動いていないときは写さない）
    std::array<float, 4> cv;
    if (f.formantShift != 0.0f)
    {
        Settings s = settings;
        s.formant = formantWithCurve (f);
        cv = eqFormantCentres (s, anchors, 0);
    }
    else
        cv = eqFormantCentres (settings, anchors, 0);
    const auto cu = eqFormantCentres (settings, anchors, 1);
    const float f0 = f.voiced && f.period > 0.0f ? static_cast<float> (fs / f.period * pitchRatioFor (f)) : 0.0f;
    eqVoiced.setTarget (0, f0, settings.eq[0]);
    for (int k = 0; k < 4; ++k)
    {
        eqVoiced.setTarget (k + 1, cv[static_cast<size_t> (k)], settings.eq[static_cast<size_t> (k + 1)]);
        eqUnvoiced.setTarget (k, cu[static_cast<size_t> (k)], settings.unvoicedEq[static_cast<size_t> (k)]);
    }
}

void Engine::selectInput (const float* const* in, int numIn, int n, float* out)
{
    if (numIn <= 0)
    {
        std::fill (out, out + n, 0.0f);
        return;
    }
    if (numIn < 2)
    {
        std::copy (in[0], in[0] + n, out);
        stat.channel.store (0);
        return;
    }

    switch (settings.inputChannel)
    {
        case InputChannel::ch1: std::copy (in[0], in[0] + n, out); stat.channel.store (0); return;
        case InputChannel::ch2: std::copy (in[1], in[1] + n, out); stat.channel.store (1); return;
        case InputChannel::average:
            for (int i = 0; i < n; ++i)
                out[i] = 0.5f * (in[0][i] + in[1][i]);
            stat.channel.store (2);
            return;
        case InputChannel::automatic:
            break;
    }

    // 自動: 大きいほうを使う。もう片方が 2 秒続けて 6dB 以上大きいと切り替える
    const float a = static_cast<float> (std::exp (-n / (0.3 * fs)));
    for (int c = 0; c < 2; ++c)
    {
        double e = 0.0;
        for (int i = 0; i < n; ++i)
            e += static_cast<double> (in[c][i]) * in[c][i];
        chPower[c] = a * chPower[c] + (1.0f - a) * static_cast<float> (e / n);
    }
    const int other = 1 - channel;
    if (chPower[other] > chPower[channel] * kChannelSwitchRatio && chPower[other] > 1.0e-10f)
    {
        otherLouderFor += n;
        if (otherLouderFor >= kChannelSwitchSeconds * fs)
        {
            chPrev = channel;
            channel = other;
            chFade = 0.0f;
            otherLouderFor = 0;
        }
    }
    else
        otherLouderFor = 0;

    const float step = static_cast<float> (1.0 / (kFadeSeconds * fs));
    for (int i = 0; i < n; ++i)
    {
        if (chFade < 1.0f)
        {
            out[i] = chFade * in[channel][i] + (1.0f - chFade) * in[chPrev][i];
            chFade = std::min (1.0f, chFade + step);
        }
        else
            out[i] = in[channel][i];
    }
    stat.channel.store (channel);
}

void Engine::pushInput (float v)
{
    xRing[static_cast<size_t> (inPos & xMask)] = v;
    ++inPos;

    if (inPos % decim == 0)
    {
        float acc = 0.0f;
        const int taps = static_cast<int> (lowpass.size());
        for (int j = 0; j < taps; ++j)
            acc += lowpass[static_cast<size_t> (j)] * x (inPos - 1 - j);
        dRing[static_cast<size_t> (dCount & dMask)] = acc;
        ++dCount;
    }

    if (inPos >= nextFrameAt)
    {
        analyzeFrame();
        nextFrameAt += hop;
    }
}

void Engine::analyzeFrame()
{
    // いちばん新しい窓をピッチ検出に渡す。高さが決まるのは、先読みの分（lag フレーム）だけ前のフレーム
    const int wp = detector.windowLength();
    double e = 0.0;
    for (int i = 0; i < wp; ++i)
    {
        // 始まった直後で、まだ届いていない所は 0（輪は 0 で埋めてある）
        const int64_t k = dCount - wp + i;
        const float v = k < 0 ? 0.0f : dRing[static_cast<size_t> (k & dMask)];
        scratch[static_cast<size_t> (i)] = v;
        e += static_cast<double> (v) * v;
    }
    const float levelDb = static_cast<float> (10.0 * std::log10 (e / wp + 1.0e-20));
    pendingLevel[static_cast<size_t> (rawCount % kPendingRing)] = levelDb;
    ++rawCount;
    rawPeak = std::max (levelDb, rawPeak - kPeakDecayDbPerSec * static_cast<float> (hop / fs));
    float up = 0.0f, down = 0.0f;
    if (tuning.voicingCues)
        voicingCue (wp, levelDb, up, down);
    repair.observeLevel (levelDb, static_cast<float> (hop / fs));
    PitchResult pitch;
    if (detector.analyze (scratch.data(), up, down, pitch))
        finalizeFrame (pitch);
}

// 周期性以外の手がかりから、有声の観測に掛ける倍率（log10）を求める（scratch にピッチ検出の窓がある）。
// 声（母音）は高域が低域よりずっと弱く、さ行・は行などの摩擦音や息は高域が強い。最近の一番大きい音よりずっと小さい所は、息や背景の音とみる。
// 有声に寄せる分（up）は、声の出だし（音量が上がっていく途中）でだけ効かせる。黙っている間の低い背景の音も低域が強いため
void Engine::voicingCue (int wp, float levelDb, float& up, float& down)
{
    for (int i = 0; i < cueSize; ++i)
        cueBuf[static_cast<size_t> (i)] = i < wp ? Fft::Complex (scratch[static_cast<size_t> (i)] * cueWindow[static_cast<size_t> (i)], 0.0f) : Fft::Complex {};
    cueFft.transform (cueBuf.data(), cueSize, false);
    const double binHz = fsd / cueSize;
    const int lo0 = std::max (1, static_cast<int> (std::ceil (kCueLowLo / binHz))), lo1 = static_cast<int> (std::floor (kCueLowHi / binHz));
    const int hi0 = static_cast<int> (std::ceil (kCueHighLo / binHz)), hi1 = std::min (cueSize / 2, static_cast<int> (std::floor (0.4 * fsd / binHz)));
    double low = 0.0, high = 0.0;
    for (int k = lo0; k <= lo1; ++k)
        low += std::norm (cueBuf[static_cast<size_t> (k)]);
    for (int k = hi0; k <= hi1; ++k)
        high += std::norm (cueBuf[static_cast<size_t> (k)]);
    // 帯域の幅の違いはそのまま（声では高域がもともと弱いので、その差も手がかりの内）
    const float tilt = static_cast<float> (10.0 * std::log10 ((high + 1.0e-20) / (low + 1.0e-20)));
    const float t = std::clamp (-(tilt - kCueTiltCentre) * kCueTiltSlope, -1.0f, 1.0f);
    const float before = rawCount >= 3 ? pendingLevel[static_cast<size_t> ((rawCount - 3) % kPendingRing)] : -120.0f;
    const float rise = std::clamp ((levelDb - before - kCueRiseNone) / (kCueRiseFull - kCueRiseNone), 0.0f, 1.0f);
    pendingTilt[static_cast<size_t> ((rawCount - 1) % kPendingRing)] = t;
    up = std::max (0.0f, t) * rise;
    down = std::min (0.0f, t) + std::clamp ((levelDb - rawPeak + kCueQuietDb) * kCueQuietSlope, -1.0f, 0.0f);
}

void Engine::finalizeFrame (const PitchResult& rawPitch)
{
    // 落とした音の i 番目の標本の時刻（元の標本の番号）
    const int64_t newest = dCount - 1;
    Frame& f = frameSlot (frameCount);
    f = Frame {};
    f.centre = frameCentre (frameCount);
    const float levelDb = pendingLevel[static_cast<size_t> (frameCount % kPendingRing)];
    levelPeak = std::max (levelDb, levelPeak - kPeakDecayDbPerSec * static_cast<float> (hop / fs));
    PitchResult pitch = rawPitch;
    if (repair.enabled())
    {
        // このフレームの窓（分析したときの、落とした音の新しい端から wp 個）。輪にもう残っていなければ渡さない
        const int wp = detector.windowLength();
        const int64_t end = ((frameCount + 1) * hop) / decim;
        const int64_t start = end - wp;
        const bool available = start >= 0 && dCount - start <= dMask;
        if (available)
            for (int i = 0; i < wp; ++i)
                repairWin[static_cast<size_t> (i)] = dRing[static_cast<size_t> ((start + i) & dMask)];
        pitch = repair.adjust (rawPitch, available ? repairWin.data() : nullptr, wp, levelDb, levelPeak,
                               pendingTilt[static_cast<size_t> (frameCount % kPendingRing)], settings.pitchMin, f.centre / fs);
    }

    // F1〜F4: 窓の中心をフレームの中心にそろえる（まだ届いていなければ、いちばん新しい所で終わる窓）
    const int wt = tracker.windowLength();
    const bool usable = pitch.voiced && levelDb > kSilentDb && levelDb > levelPeak - kBelowPeakDb;
    const auto anchors = WarpMap::separateAnchors (settings.anchor);
    if (dCount >= wt)
    {
        int64_t end = static_cast<int64_t> (std::llround ((f.centre + lpDelay + 1.0) / decim - 1.0)) + (wt - 1) / 2;
        end = std::min (end, newest);
        for (int i = 0; i < wt; ++i)
            scratch[static_cast<size_t> (i)] = dRing[static_cast<size_t> ((end - wt + 1 + i) & dMask)];
        tracker.analyze (scratch.data(), usable, anchors, f.fm);
    }
    else
        tracker.analyze (scratch.data(), false, anchors, f.fm);
    f.voiced = pitch.voiced;
    f.period = pitch.voiced ? static_cast<float> (fs / pitch.f0) : 0.0f;
    // 高さに応じた可変（4.2）: 曲線の値（高さが取れないときは 0 = つまみのとおり）へ、時定数でならして近づける。
    // フレームは決まった順に来るので、ブロックの大きさによらない
    {
        const auto follow = [this] (float& cur, float target, float ms)
        {
            if (ms <= 0.0f)
                cur = target;
            else
                cur += (1.0f - std::exp (-static_cast<float> (hop / (ms * 0.001 * fs)))) * (target - cur);
            // 十分近づいたら、ちょうどの値にする（曲線が 0 のときに、前とまったく同じ音に戻るように）
            if (std::abs (target - cur) < 1.0e-4f)
                cur = target;
        };
        const float hz = pitch.voiced ? pitch.f0 : 0.0f;
        follow (curvePitch, settings.pitchCurve.at (hz), settings.pitchCurveTime);
        follow (curveFormant, settings.formantCurve.at (hz), settings.formantCurveTime);
        f.pitchShift = curvePitch;
        f.formantShift = curveFormant;
        stat.curvePitch.store (curvePitch);
        stat.curveFormant.store (curveFormant);
    }
    stat.voicing[static_cast<size_t> (frameCount % EngineStatus::kVoicingHistory)].store (pitch.voiced);
    ++frameCount;
    stat.voicingCount.store (frameCount);
    stat.f0.store (pitch.voiced ? pitch.f0 : 0.0f);
    if (frameLog != nullptr)
        frameLog->push_back ({ static_cast<float> (f.centre / fs), pitch.voiced ? 1.0f : 0.0f, pitch.voiced ? pitch.f0 : 0.0f });
    for (int k = 0; k < 4; ++k)
    {
        stat.formant[static_cast<size_t> (k)].store (f.fm.f[static_cast<size_t> (k)]);
        stat.tracked[static_cast<size_t> (k)].store (f.fm.tracked[static_cast<size_t> (k)]);
    }
}

double Engine::frameCentre (int64_t j) const
{
    // j 番目のフレームは、入力が (j + 1) × hop 標本届いたときに分析する。そのときの落とした音の一番新しい標本から、窓の半分だけ前
    // （高さが決まるのは、さらに先読みの lag フレーム後）
    const int64_t dc = ((j + 1) * hop) / decim;
    return static_cast<double> (dc * decim - 1 - lpDelay) - 0.5 * (detector.windowLength() - 1) * decim;
}

int64_t Engine::nearestFrame (double t) const
{
    int64_t j = std::max<int64_t> (0, static_cast<int64_t> (std::llround ((t - frameCentre (0)) / hop)));
    if (j > 0 && std::abs (frameCentre (j - 1) - t) < std::abs (frameCentre (j) - t))
        --j;
    else if (std::abs (frameCentre (j + 1) - t) < std::abs (frameCentre (j) - t))
        ++j;
    return j;
}

int64_t Engine::inPosWhenKnown (double t) const
{
    // frameAt が使う（一番近い）フレームが決まる時刻
    return (nearestFrame (t) + 1 + lag) * hop;
}

const Engine::Frame& Engine::frameAt (double t, int64_t availInPos) const
{
    static const Frame none {};
    int64_t latest = frameCount - 1;
    if (availInPos != INT64_MAX)
        latest = std::min (latest, availInPos / hop - 1 - lag);
    if (latest < 0)
        return none;
    int64_t j = nearestFrame (t);
    j = std::clamp (j, std::max<int64_t> (0, frameCount - kFrameRing + 1), latest);
    return frameSlot (j);
}

void Engine::placeMarks()
{
    if (frameCount == 0)
        return;
    auto push = [this] (int64_t t, float period, bool voiced, int64_t ready, double score)
    {
        markAt (markCount) = { t, period, voiced, ready };
        ++markCount;
        if (voiced && markLog != nullptr)
            markLog->push_back ({ static_cast<double> (t), period, 1.0, score });
    };
    constexpr double kNoScore = -2.0; // 相互相関で探していない印（有声の始まり）の、記録の値
    if (markCount == 0)
    {
        // 最初の印は、最初のフレームの時刻に置く（ブロックの区切りによらないように）
        push (static_cast<int64_t> (std::floor (frameCentre (0))), 0.0f, false, (1 + lag) * hop, kNoScore);
        markCursor = 0;
    }

    // 決まったフレームと届いた入力で置ける所まで置く（どの道も、印を 1 つ先へ進めるか抜ける。上限は念のためで、輪の大きさ）
    for (int guard = 0; guard < kMarkRing; ++guard)
    {
        const Mark last = markAt (markCount - 1);
        // 次の印のあたり（有声の後は 1 周期先、無声の後は一定の間隔の先）のフレームで、有声か無声かを決める
        const int64_t tn = last.t + unvoicedStep;
        const double probe = last.voiced ? static_cast<double> (last.t) + last.period : static_cast<double> (tn);
        if (nearestFrame (probe) >= frameCount) // 使うフレームがまだ決まっていない
            break;
        const Frame& f = frameAt (probe);
        const int64_t knownAt = std::max (last.ready, inPosWhenKnown (probe));
        if (! f.voiced)
        {
            push (tn, 0.0f, false, knownAt, kNoScore);
            continue;
        }
        int64_t t = 0, readyAt = 0;
        double score = kNoScore;
        if (! (last.voiced ? nextVoicedMark (last, f.period, t, readyAt, score) : firstVoicedMark (f, tn, t, readyAt)))
            break;
        push (t, f.period, true, std::max (knownAt, readyAt), score);
    }
}

// 前の有声の印の 1 周期先を、波形の重なり（正規化した相互相関）で探す
bool Engine::nextVoicedMark (const Mark& last, float period, int64_t& t, int64_t& readyAt, double& score)
{
    const int lw = std::max (8, static_cast<int> (std::lround (period)));
    const int64_t lo = last.t + static_cast<int64_t> (std::floor (0.8 * period));
    const int64_t hi = last.t + static_cast<int64_t> (std::ceil (1.2 * period));
    if (hi + lw / 2 >= inPos)
        return false;
    int shift = 0;
    if (! bestLag (last.t - lw / 2, lw, static_cast<int> (lo - last.t), static_cast<int> (hi - last.t), shift, score))
        return false;
    t = last.t + shift;
    readyAt = hi + lw / 2 + 1;
    return true;
}

// base から length 標本の波形と一番よく重なる（正規化した相互相関）ずれを、lagLo〜lagHi の中で探す。
// base + lagHi + length − 1 まで届いていること。範囲が長すぎて比べられなければ false
bool Engine::bestLag (int64_t base, int length, int lagLo, int lagHi, int& shift, double& score)
{
    const int span = lagHi + length;
    if (span > static_cast<int> (corr.size()))
        return false;
    for (int i = 0; i < span; ++i)
        corr[static_cast<size_t> (i)] = x (base + i);
    double refE = 0.0;
    for (int i = 0; i < length; ++i)
        refE += static_cast<double> (corr[static_cast<size_t> (i)]) * corr[static_cast<size_t> (i)];
    score = -2.0;
    for (int d = lagLo; d <= lagHi; ++d)
    {
        double num = 0.0, e = 0.0;
        for (int i = 0; i < length; ++i)
        {
            const double v = corr[static_cast<size_t> (d + i)];
            num += corr[static_cast<size_t> (i)] * v;
            e += v * v;
        }
        const double s = num / std::sqrt (refE * e + 1.0e-30);
        if (s > score)
        {
            score = s;
            shift = d;
        }
    }
    return true;
}

// 有声の始まり: from からの 1 周期の中で、声帯のパルスらしい所に印を置く。
// そのフレームの LPC で声道の響きを除いた音（残差）の一番大きい所。LPC がなければ、元の音の一番大きい所。
// （元の音のままだと、声の出だしで音量が上がっていく途中は、パルスでない響きの山を選ぶことがあり、
//   以後の印もその位置を保つので、声の区間ごとにパルスに対する印の位置が運次第になっていた）
bool Engine::firstVoicedMark (const Frame& f, int64_t from, int64_t& t, int64_t& readyAt)
{
    const int len = static_cast<int> (std::lround (f.period));
    if (from + len >= inPos)
        return false;
    t = from;
    readyAt = from + len + 1;
    // 落とした音の番号で、from 〜 from + len − 1 に当たる範囲
    const int64_t d0 = static_cast<int64_t> (std::ceil ((static_cast<double> (from) + lpDelay + 1.0) / decim - 1.0));
    const int64_t d1 = static_cast<int64_t> (std::floor ((static_cast<double> (from + len - 1) + lpDelay + 1.0) / decim - 1.0));
    const int order = f.fm.lpcOrder;
    if (f.fm.lpcValid && d1 >= d0 && d0 - order - 1 >= 0 && d0 - order - 1 > dCount - static_cast<int64_t> (dRing.size()))
    {
        if (d1 >= dCount)
            return false;
        const auto dr = [this] (int64_t k) { return dRing[static_cast<size_t> (k & dMask)]; };
        float bestE = -1.0f;
        int64_t bestD = d0;
        for (int64_t d = d0; d <= d1; ++d)
        {
            double e = 0.0;
            for (int k = 0; k <= order; ++k)
            {
                const int64_t j = d - k;
                const double y = dr (j) - kLpcPreEmphasis * dr (j - 1);
                e += f.fm.lpc[static_cast<size_t> (k)] * y;
            }
            if (static_cast<float> (std::abs (e)) > bestE)
            {
                bestE = static_cast<float> (std::abs (e));
                bestD = d;
            }
        }
        // 落とした音の番号から、入力の時刻へ
        t = std::clamp<int64_t> ((bestD + 1) * decim - 1 - lpDelay, from, from + len - 1);
        // 落とした音の d1 番目は、入力が (d1 + 1) × decim 標本届いたときにできる
        readyAt = std::max (readyAt, (d1 + 1) * decim);
    }
    else
    {
        float bestV = -1.0f;
        for (int i = 0; i < len; ++i)
        {
            const float v = std::abs (x (from + i));
            if (v > bestV)
            {
                bestV = v;
                t = from + i;
            }
        }
    }
    return true;
}

float Engine::ratioFor (const Frame& f, int stream)
{
    // 写像は、入力（つまみ、差、目印、F4以降）が同じ流れの前の断片と同じなら作り直さない。
    // 無声の流れは、無声フォルマント・無声の差・無声F4以降を使う（目印の位置は有声と同じ）
    auto& w = warps[static_cast<size_t> (stream)];
    const bool v = stream == 0;
    const float formant = v ? formantWithCurve (f) : settings.unvoicedFormant;
    const auto& delta = v ? settings.delta : settings.unvoicedDelta;
    const AboveF4 above = v ? settings.aboveF4 : settings.unvoicedAboveF4;
    const auto& anchors = settings.warpMode == WarpMode::formants ? f.fm.f : settings.anchor;
    if (! w.valid || formant != w.formant || delta != w.delta || anchors != w.anchors || above != w.above)
    {
        w.map.build (formant, delta, anchors, above);
        w.formant = formant;
        w.delta = delta;
        w.anchors = anchors;
        w.above = above;
        w.valid = true;
    }
    return std::clamp (w.map.uniformRatio(), kMinRatio, kMaxRatio);
}

Engine::VoicedShape Engine::voicedShape (const Mark& m, const Frame& f)
{
    // 倍率 ≥ 1 なら元の断片は 2 周期で、伸縮後は 2 周期 / 倍率。倍率 < 1 なら伸縮後を 2 周期にそろえる（元は 2 周期 × 倍率）
    VoicedShape s;
    s.ratio = ratioFor (f, 0);
    s.pitchRatio = pitchRatioFor (f);
    s.halfOut = std::max (2, static_cast<int> (std::lround (s.ratio >= 1.0f ? m.period / s.ratio : m.period)));
    s.halfIn = static_cast<float> (s.halfOut) * s.ratio;
    s.lifter = voicedLifter (m.period);
    return s;
}

bool Engine::voicedThroughout (int64_t from, int64_t to, int64_t availInPos) const
{
    // フレームは hop ごとなので、半分の間隔で見れば、間のフレームを見落とさない
    const int64_t step = std::max (1, hop / 2);
    for (int64_t t = from; t < to; t += step)
        if (! frameAt (static_cast<double> (t), availInPos).voiced)
            return false;
    return frameAt (static_cast<double> (to), availInPos).voiced;
}

bool Engine::anyVoiced (int64_t from, int64_t to, int64_t availInPos) const
{
    const int64_t step = std::max (1, hop / 2);
    for (int64_t t = from; t < to; t += step)
        if (frameAt (static_cast<double> (t), availInPos).voiced)
            return true;
    return frameAt (static_cast<double> (to), availInPos).voiced;
}

bool Engine::loadSegment (int64_t centre, int half)
{
    float peak = 0.0f;
    for (int j = -half; j <= half; ++j)
    {
        const float v = x (centre + j);
        seg[static_cast<size_t> (half + j)] = v;
        peak = std::max (peak, std::abs (v));
    }
    return peak >= kSilentGrainPeak;
}

bool Engine::makeGrain (int64_t centreIn, float halfIn, int halfOut, float ratio, const WarpMap* correction, int lifter, int stream, bool powerWindow)
{
    const int hi = static_cast<int> (std::ceil (halfIn));
    if (centreIn + hi >= inPos || 2 * hi + 1 > static_cast<int> (seg.size()))
        return false;
    // 無音の断片は、作らずに 0 を出す（手前のゲートが閉じている間など。伸縮や補正の FFT を省く）
    if (! loadSegment (centreIn, hi))
    {
        std::fill (grainOut.begin(), grainOut.begin() + 2 * halfOut + 1, 0.0f);
        return true;
    }
    grain.make (seg.data(), hi, halfIn, halfOut, ratio, correction, lifter, grainOut.data(), centreIn, stream, powerWindow);
    return true;
}

void Engine::writeGrain (std::vector<float>& acc, double centreOut, int halfOut, int64_t from)
{
    const int64_t c = static_cast<int64_t> (std::llround (centreOut));
    for (int i = 0; i <= 2 * halfOut; ++i)
    {
        const int64_t t = c - halfOut + i;
        if (t < from)
            continue;
        acc[static_cast<size_t> (t & accMask)] += grainOut[static_cast<size_t> (i)];
    }
}

bool Engine::startVoicedRun (int64_t o)
{
    // 声の出だし: 有声と無声のつなぎは、フレームが有声になった時刻から始まるが、前は最初の有声の断片を出力の直前に、
    // 先へ進んでいた出力の印の時刻に置いていたので、つなぎの間に有声の流れが空になっていた（録音した声で、つなぎの始まりから
    // 最初の断片の中心まで中央値 9ms。出力が入力より 3dB 以上へこむ出だしが 16 中 5）。
    // そこで、最初の有声の印が決まったらすぐ、その印の時刻に最初の断片を置き、同じ断片を出力の印の間隔で前へ繰り返して、
    // つなぎの始まりまで有声の流れを埋める。
    int64_t i = std::max (markCursor, markCount - kMarkRing + 1);
    while (i < markCount && ! markAt (i).voiced)
        ++i;
    if (i >= markCount)
        return false;
    const Mark m = markAt (i);
    if (inPos < m.ready)
        return false;
    // 使うフレームは、印が決まる時点で決まっているものに限る（ブロックの大きさによらないように）
    const VoicedShape shape = voicedShape (m, frameAt (static_cast<double> (m.t), m.ready));
    const int halfOut = shape.halfOut;
    // 断片の元の音が全部届き、印も決まっている入力の時刻。この時刻に初めて届いたブロックで作るので、
    // 「この時刻 − 遅延」より後の出力はまだ出していない（どのブロックの大きさでも）
    const int64_t when = std::max (m.ready, m.t + static_cast<int64_t> (std::ceil (shape.halfIn)) + 1);
    if (inPos < when)
        return false;
    const int64_t earliest = when - latency;
    const double first = std::max (static_cast<double> (m.t), static_cast<double> (earliest + halfOut));
    if (! makeVoicedGrain (m, shape))
        return false;
    writeGrain (accVoiced, first, halfOut, std::max (o, earliest));
    if (grainLog != nullptr)
        grainLog->push_back ({ first, static_cast<double> (m.t), m.period, 0.0 });

    // つなぎの始まり: 最初の断片から前へ、フレームが有声のあいだ（半フレームごとに見る）
    int64_t onset = static_cast<int64_t> (std::floor (first));
    const int64_t limit = onset - 2 * (tMax + fadeSamples);
    const int64_t look = std::max (1, hop / 2);
    while (onset - look >= limit && frameAt (static_cast<double> (onset - look), m.ready).voiced)
        onset -= look;
    const double step = m.period / shape.pitchRatio;
    for (int k = 1; k < 64; ++k)
    {
        const double c = first - k * step;
        if (c + step <= static_cast<double> (onset))
            break;
        const int64_t start = static_cast<int64_t> (std::llround (c)) - halfOut;
        if (start < earliest || start < o)
        {
            if (backfillLog != nullptr)
                backfillLog->push_back ({ static_cast<double> (onset), c, start < earliest ? -2.0 : -1.0 });
            break;
        }
        writeGrain (accVoiced, c, halfOut, o);
        if (backfillLog != nullptr)
            backfillLog->push_back ({ static_cast<double> (onset), c, 1.0 });
    }
    markCursor = i;
    nextVoiced = first + step;
    voicedRun = true;
    tailMark = m;
    return true;
}

void Engine::synthesize (int64_t o, int64_t e)
{
    // 有声の流れ: 出力の印 nextVoiced に、その時刻より前の一番新しい元の印の断片を置く。
    // 使う印とフレームは、入力が「nextVoiced − 探索下限の周期 ＋ 遅延」まで届いた時点で決まっていたものに限る
    // （断片を作るのはそれより後なので、どのブロックの大きさでも同じものを使える）。
    // 声の出だし（無声の後の最初の有声の印）だけは startVoicedRun で置く
    if (nextVoiced < static_cast<double> (o))
        nextVoiced = static_cast<double> (o);
    // 断片を置くのを次のブロックへ回してよいか。断片は順に置くので、周期が急に長くなると（ガラガラ声の保ちや「んー」の対策で
    // 周期が倍になるなど）、次の断片が今の断片より前から始まることがある。今の断片の書き始めだけで決めると、次の断片の頭が
    // ブロックの切れ目で切り捨てられ（ブロックの大きさで出力が変わり、波形も途切れる）。そこで、使う印とフレームが決まる
    // 入力の時刻（avail = nextVoiced − 周期の上限 ＋ 遅延）にもう届いていれば、書き始めがまだ先でも置く。
    // 届いていなければ、半分の長さが周期の上限以下の断片はこのブロックにかからないので、次のブロックへ回せる
    const auto voicedLater = [this, e] (int halfOut)
    {
        return std::floor (nextVoiced) - tMax > static_cast<double> (e)
               && nextVoiced - halfOut >= static_cast<double> (e);
    };
    for (int guard = 0; guard < 8192 && markCount > 0; ++guard)
    {
        if (! voicedRun && startVoicedRun (o))
            continue;
        const int64_t avail = static_cast<int64_t> (std::floor (nextVoiced)) - tMax + latency;
        markCursor = std::max (markCursor, markCount - kMarkRing + 1);
        while (markCursor + 1 < markCount)
        {
            const Mark& next = markAt (markCursor + 1);
            if (static_cast<double> (next.t) > nextVoiced || next.ready > avail)
                break;
            // 無声の後の最初の有声の印へは進まない（startVoicedRun が置く）
            if (! voicedRun && next.voiced)
                break;
            ++markCursor;
        }
        const Mark m = markAt (markCursor);
        if (! m.voiced && voicedRun && tailMark.voiced && tailMark.period > 0.0f)
        {
            // 声の終わり: 有声から無声へのつなぎ（10ms）は、出力のフレームが無声になった時刻から始まるが、有声の流れは
            // 元の印が無声になった所で断片が尽き、つなぎの途中で空になっていた（録音した声で、つなぎの始まりから約 2〜5ms で
            // 10dB 下がり、出力が 5dB ほどへこんでいた）。そこで、最後の有声の印から同じ周期で仮の印を延ばし、その位置の
            // 入力から断片を作って、つなぎが終わるまで置く（同じ断片の繰り返しではないので、大きさは入力の減り方に従う）。
            // 断片の書き始めより前のつなぎの長さの間に有声のフレームがあれば、その断片の所ではまだつなぎの途中
            const VoicedShape probe = voicedShape (tailMark, frameAt (static_cast<double> (tailMark.t), avail));
            const int64_t c = static_cast<int64_t> (std::floor (nextVoiced));
            if (anyVoiced (c - probe.halfOut - fadeSamples, c - probe.halfOut, avail))
            {
                const double k = std::floor ((nextVoiced - static_cast<double> (tailMark.t)) / tailMark.period);
                Mark vm = tailMark;
                vm.t = tailMark.t + static_cast<int64_t> (std::llround (std::max (0.0, k) * tailMark.period));
                const VoicedShape shape = voicedShape (vm, frameAt (static_cast<double> (vm.t), avail));
                if (voicedLater (shape.halfOut))
                    break;
                if (! makeVoicedGrain (vm, shape))
                    break;
                writeGrain (accVoiced, nextVoiced, shape.halfOut, o);
                if (grainLog != nullptr)
                    grainLog->push_back ({ nextVoiced, static_cast<double> (vm.t), vm.period, 1.0 });
                nextVoiced += vm.period / shape.pitchRatio;
                continue;
            }
        }
        if (! m.voiced || ! voicedRun)
        {
            // 次に有声の断片が来ても、その書き始め（nextVoiced − 周期の上限）が次のブロックより前にならない所で止める
            if (nextVoiced - (tMax + 1) >= static_cast<double> (e))
                break;
            nextVoiced += unvoicedStep;
            voicedRun = false;
            continue;
        }
        const VoicedShape shape = voicedShape (m, frameAt (static_cast<double> (m.t), avail));
        if (voicedLater (shape.halfOut))
            break;
        if (! makeVoicedGrain (m, shape))
            break;
        writeGrain (accVoiced, nextVoiced, shape.halfOut, o);
        if (grainLog != nullptr)
            grainLog->push_back ({ nextVoiced, static_cast<double> (m.t), m.period, 0.0 });
        nextVoiced += m.period / shape.pitchRatio;
        tailMark = m;
    }

    // 無声の流れ: 一定の間隔 U で、伸縮後の長さを ±U にそろえる（重なりの和が一定）
    if (nextUnvoiced < static_cast<double> (o))
        nextUnvoiced = static_cast<double> (o);
    for (int guard = 0; guard < 8192; ++guard)
    {
        if (nextUnvoiced - unvoicedStep >= static_cast<double> (e))
            break;
        const int64_t c = static_cast<int64_t> (std::llround (nextUnvoiced));
        // 断片の範囲と、その前のつなぎの長さの間ずっと有声なら、無声の重みは 0 なので作らない
        const int64_t avail = c - unvoicedStep + latency; // 断片を作り始める時点で届いている入力
        if (voicedThroughout (c - unvoicedStep - fadeSamples, c + unvoicedStep, avail))
        {
            nextUnvoiced += unvoicedStep;
            continue;
        }
        const float ratio = ratioFor (frameAt (static_cast<double> (c), avail), 1);
        const float halfIn = static_cast<float> (unvoicedStep) * ratio;
        // 伸縮するときは、重なる 2 つの断片の中身が元の音の少しずれた位置から来て別物になる。ハン窓で重ねると、つなぎ目で強さが
        // 半分に下がり、1/U の周期の強弱の揺れ（ブーン、ピロピロ）になるので、強さの合計が一定になる窓（ハン窓の平方根）にする。
        // 切り出す位置も、0〜U/2 だけ前へ、時刻から決まる乱数でずらす。伸縮しないときは、どちらもしない（そのまま元に戻るため）
        const bool stretched = isStretched (ratio);
        const int64_t from = stretched ? c - unvoicedJitter (c) : c;
        if (! makeGrain (from, halfIn, unvoicedStep, ratio, correctionFor (1), lifterUnvoiced, 1, stretched))
            break;
        writeGrain (accUnvoiced, nextUnvoiced, unvoicedStep, o);
        nextUnvoiced += unvoicedStep;
    }
}

// 有声（1）か無声（0）へ、重みを 1 標本分進める
void Engine::advanceFade (bool voiced)
{
    const float step = kHalfPi / static_cast<float> (fadeSamples);
    theta = voiced ? std::min (kHalfPi, theta + step) : std::max (0.0f, theta - step);
}

// 2 つの流れに EQ をかけて、今の重みでつなぐ
float Engine::mixStreams (float voiced, float unvoiced)
{
    const float v = eqVoiced.process (voiced), u = eqUnvoiced.process (unvoiced);
    if (streamLog != nullptr)
        streamLog->push_back ({ v, u, theta });
    // つなぎ終わった所は、重みをちょうど 1 と 0 にする（無声の断片を作らなかった所に、前の断片の裾を混ぜない）
    if (theta >= kHalfPi)
        return v;
    if (theta <= 0.0f)
        return u;
    return std::sin (theta) * v + std::cos (theta) * u;
}

// 標準のモード: mono の len 標本を入れ、遅延の分だけ前の出力を len 標本出す
void Engine::processStandard (float* out, int len, float* delayedInput)
{
    for (int i = 0; i < len; ++i)
        pushInput (mono[static_cast<size_t> (i)]);

    placeMarks();
    const int64_t o = outPos;
    synthesize (o, o + len);

    // 有声か無声かは、時刻に一番近いフレームで決める。フレームは hop ごとにしか変わらないので、
    // 次のフレームとの真ん中に届くまでは求め直さない（真ん中より手前なら、一番近いフレームは同じ）
    bool voiced = false;
    int64_t recheckAt = o;
    for (int i = 0; i < len; ++i)
    {
        const int64_t t = o + i;
        if (t >= recheckAt)
        {
            const Frame& f = frameAt (static_cast<double> (t));
            voiced = f.voiced;
            updateEqTargets (f);
            const int64_t j = nearestFrame (static_cast<double> (t));
            recheckAt = std::max (t + 1, static_cast<int64_t> (std::ceil (0.5 * (frameCentre (j) + frameCentre (j + 1)))));
        }
        advanceFade (voiced);
        float& v = accVoiced[static_cast<size_t> (t & accMask)];
        float& u = accUnvoiced[static_cast<size_t> (t & accMask)];
        out[i] = mixStreams (v, u);
        v = 0.0f;
        u = 0.0f;
        if (delayedInput != nullptr)
            delayedInput[i] = x (t);
    }
    outPos += len;
}

void Engine::process (const float* const* in, int numIn, float* out, int n, float* delayedInput)
{
    for (int done = 0; done < n;)
    {
        const int len = std::min (n - done, static_cast<int> (mono.size()));
        const float* chans[2] = { nullptr, nullptr };
        for (int c = 0; c < std::min (numIn, 2); ++c)
            chans[c] = in[c] + done;
        selectInput (chans, std::min (numIn, 2), len, mono.data());
        float* const delayed = delayedInput != nullptr ? delayedInput + done : nullptr;
        if (zeroLatency())
            processLowLatency (out + done, len, delayed);
        else
            processStandard (out + done, len, delayed);
        done += len;
    }
}

} // namespace vcab::shift
