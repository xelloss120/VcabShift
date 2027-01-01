// 遅延 0 のモード（CLAUDE.md の 2.1）。
// ピッチ検出は先読みをせず、決まっている一番新しいフレーム（窓の中心は、探索下限の周期 1 つ分ほど前）の高さと有声・無声を使う。
// 断片は、中心が決まったら書き始めの時刻から標本ごとに読む。読む位置が入力の新しい端を越えないよう、元の音の中心を少し前に取る。
#include "Engine.h"

#include <algorithm>
#include <cmath>

namespace vcab::shift
{

namespace
{
constexpr double kLowFirSeconds = 0.004;   // 補正の FIR の長さ
constexpr double kReuseWithin = 0.35;      // 前の断片の元の位置とこの周期より近ければ、同じ周期とみなす
constexpr double kMinMarkScore = 0.3;      // 相互相関がこれより低い印は信用せず、周期で延ばす
} // namespace

void Engine::prepareLowLatency()
{
    for (auto& s : lowStreams)
        s.correction.prepare (std::max (16, static_cast<int> (std::lround (kLowFirSeconds * fs))));
}

void Engine::resetLowLatency()
{
    for (auto& s : lowStreams)
    {
        s.count = 0;
        s.next = 0.0;
        s.correction.reset();
    }
    lowRun = LowVoicedRun {};
}

// 1 標本ずつ入れて出すので、ブロックの大きさによらず同じ出力になる
void Engine::processLowLatency (float* out, int len, float* delayedInput)
{
    for (int i = 0; i < len; ++i)
    {
        pushInput (mono[static_cast<size_t> (i)]);
        out[i] = lowLatencySample (outPos);
        if (delayedInput != nullptr)
            delayedInput[i] = x (outPos);
        ++outPos;
    }
}

float Engine::lowLatencySample (int64_t t)
{
    if (frameCount == 0)
        return 0.0f;
    const Frame& f = frameSlot (frameCount - 1);
    if (f.voiced || lowRun.active)
        lowPlaceMarks (f);
    advanceFade (f.voiced && lowRun.active);
    if (! f.voiced && theta <= 0.0f)
        lowRun.active = false;

    if (inPos % hop == 0) // フレームが新しくなった
    {
        updateEqTargets (f);
        if (lowRun.active)
            lowUpdateCorrection (0, f);
        if (theta < kHalfPi || ! f.voiced)
            lowUpdateCorrection (1, f);
    }
    if (lowRun.active)
        lowScheduleVoiced (f, t);
    lowScheduleUnvoiced (f, t);

    // 重みが 0 の流れは計算しない（断片の予定は進めてあるので、重みがついた標本からすぐ鳴らせる）
    const float v = lowRender (lowStreams[0], t, theta > 0.0f);
    const float u = lowRender (lowStreams[1], t, theta < kHalfPi);
    return mixStreams (v, u);
}

void Engine::LowVoicedRun::addMark (double t)
{
    if (markCount < static_cast<int> (marks.size()))
        ++markCount;
    else
        std::copy (marks.begin() + 1, marks.end(), marks.begin());
    marks[static_cast<size_t> (markCount - 1)] = t;
    if (markCount == static_cast<int> (marks.size()))
    {
        const double a = marks[1] - marks[0], b = marks[2] - marks[1], c = marks[3] - marks[2];
        period = std::max (std::min (a, b), std::min (std::max (a, b), c)); // 中央値
    }
}

// t より前の、一番新しい印。印のある範囲の外は、周期で延ばす
double Engine::LowVoicedRun::markBefore (double t) const
{
    if (t >= newest())
        return newest() + std::floor ((t - newest()) / period) * period;
    for (int i = markCount - 2; i >= 0; --i)
        if (marks[static_cast<size_t> (i)] <= t)
            return marks[static_cast<size_t> (i)];
    double in = marks[0];
    while (in > t)
        in -= period;
    return in;
}

// 有声の印を、届いた音だけで進める。比べる窓は印の手前 1 周期なので、1.2 周期先まで届けば次が決まる
void Engine::lowPlaceMarks (const Frame& f)
{
    if (! lowRun.active)
    {
        const int len = static_cast<int> (std::lround (f.period));
        const int64_t from = inPos - len - lpDelay - decim - 2;
        int64_t t = 0, readyAt = 0;
        if (from < 0 || ! firstVoicedMark (f, from, t, readyAt))
            return;
        lowRun = LowVoicedRun {};
        lowRun.active = true;
        lowRun.period = f.period;
        lowRun.addMark (static_cast<double> (t));
        lowStreams[0].next = static_cast<double> (outPos);
        return;
    }
    // 印の間隔がフレームの高さから離れすぎたら、フレームに合わせる
    if (f.voiced && (lowRun.period > 1.25 * f.period || lowRun.period < 0.8 * f.period))
        lowRun.period = f.period;
    const int lw = std::max (8, static_cast<int> (std::lround (lowRun.period)));
    const int lagLo = static_cast<int> (std::floor (0.8 * lowRun.period)), lagHi = static_cast<int> (std::ceil (1.2 * lowRun.period));
    const int64_t last = static_cast<int64_t> (lowRun.newest());
    if (last + lagHi + 1 >= inPos)
        return;
    int best = lw;
    double score = 0.0;
    if (! bestLag (last - lw + 1, lw, lagLo, lagHi, best, score))
        return;
    lowRun.addMark (static_cast<double> (last + (score < kMinMarkScore ? lw : best)));
}

// 読む位置が、いま届いている入力を越えないための余裕（元の音の中心を、出力の中心よりどれだけ前に取るか。標本数）
double Engine::lowCausalOffset (double ratio, double half)
{
    return std::abs (ratio - 1.0) * half + kLowZeroCrossings * std::max (1.0, ratio) + 1.0;
}

void Engine::lowScheduleVoiced (const Frame& f, int64_t t)
{
    auto& s = lowStreams[0];
    const double ratio = ratioFor (f, 0);
    const double period = lowRun.period;
    const double half = ratio >= 1.0 ? period / ratio : period;
    const double step = period / pitchRatioFor (f);
    while (static_cast<double> (t) >= s.next - half)
    {
        double in = lowRun.markBefore (s.next - lowCausalOffset (ratio, half));
        // 同じ周期をもう一度使うときは、前とまったく同じ位置から読む。延ばした印と後から決まった印のわずかなずれで
        // 中身が 1 つおきに変わると、1 オクターブ下の響きが混ざる
        if (lowRun.hasLastIn && std::abs (in - lowRun.lastIn) < kReuseWithin * period)
            in = lowRun.lastIn;
        lowRun.lastIn = in;
        lowRun.hasLastIn = true;
        lowPush (s, { s.next, in, half, ratio, false });
        if (grainLog != nullptr)
            grainLog->push_back ({ s.next, in, period, 0.0 });
        s.next += step;
    }
}

void Engine::lowScheduleUnvoiced (const Frame& f, int64_t t)
{
    auto& s = lowStreams[1];
    const double half = unvoicedStep;
    while (static_cast<double> (t) >= s.next - half)
    {
        // 窓と切り出しのずらしは標準と同じ
        const float ratio = ratioFor (f, 1);
        if (isStretched (ratio))
        {
            const double in = s.next - (lowCausalOffset (ratio, half) + static_cast<double> (unvoicedJitter (static_cast<int64_t> (s.next))));
            lowPush (s, { s.next, in, half, ratio, true });
        }
        else
            lowPush (s, { s.next, s.next, half, 1.0, false }); // 標本の位置がそろうので、補間の幅の分を待たずにそのまま戻る
        s.next += half;
    }
}

void Engine::lowPush (LowStream& s, const LiveGrain& g)
{
    if (s.count < LowStream::kMaxGrains)
        s.grains[static_cast<size_t> (s.count++)] = g;
}

// 補正（F1〜F4 の差、F4以降）の FIR を、届いている一番新しい音から求め直す
void Engine::lowUpdateCorrection (int stream, const Frame& f)
{
    auto& fir = lowStreams[static_cast<size_t> (stream)].correction;
    fir.beginUpdate (hop);
    const float ratio = ratioFor (f, stream);
    const WarpMap* warp = correctionFor (stream);
    if (warp == nullptr)
        return;
    // 標準の断片と同じ長さの音から包絡を求める
    const bool voiced = stream == 0;
    const float halfIn = voiced ? static_cast<float> (lowRun.period) * std::min (1.0f, ratio) : static_cast<float> (unvoicedStep) * ratio;
    const int lifter = voiced ? voicedLifter (lowRun.period) : lifterUnvoiced;
    const int hi = static_cast<int> (std::ceil (halfIn));
    if (halfIn < 4.0f || 2 * hi + 1 > static_cast<int> (seg.size()) || inPos < 2 * hi + 2)
        return;
    const int64_t centre = inPos - 1 - hi;
    if (! loadSegment (centre, hi))
        return;
    grain.makeCorrectionFir (seg.data(), hi, halfIn, ratio, *warp, lifter, centre, stream, fir.coefficients(), fir.size());
    fir.setActive();
}

// 元の音の pos を、倍率に合わせて帯域を絞った sinc で読む
float Engine::lowRead (double pos, double ratio) const
{
    const double scale = std::max (1.0, ratio);
    const int width = static_cast<int> (std::ceil (kLowZeroCrossings * scale));
    const int64_t base = static_cast<int64_t> (std::floor (pos));
    const int64_t lo = std::max<int64_t> (0, base - width + 1), hi = std::min (base + width, inPos - 1);
    const float k = static_cast<float> (kLowTableRes / scale);
    float acc = 0.0f;
    for (int64_t j = lo; j <= hi; ++j)
        acc += lowKernel.at (std::abs (static_cast<float> (pos - static_cast<double> (j))) * k) * xRing[static_cast<size_t> (j & xMask)];
    return acc / static_cast<float> (scale);
}

// 鳴っている断片を足し合わせ、補正をかける。audible が false（つなぎの重みが 0）なら、終わった断片を捨てるだけ
float Engine::lowRender (LowStream& s, int64_t t, bool audible)
{
    float acc = 0.0f;
    int kept = 0;
    for (int i = 0; i < s.count; ++i)
    {
        const LiveGrain g = s.grains[static_cast<size_t> (i)];
        const double u = static_cast<double> (t) - g.out;
        if (u >= g.half)
            continue;
        s.grains[static_cast<size_t> (kept++)] = g;
        if (! audible || u <= -g.half)
            continue;
        const float hann = 0.5f * (1.0f + std::cos (static_cast<float> (kPi * u / g.half)));
        acc += (g.powerWindow ? std::sqrt (hann) : hann) * lowRead (g.in + u * g.ratio, g.ratio);
    }
    s.count = kept;
    return s.correction.process (acc, audible);
}

} // namespace vcab::shift
