#include "FormantTracker.h"
#include "MathConstants.h"

#include "../Params.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace vcab::shift
{

namespace
{

constexpr double kPreEmphasis = kLpcPreEmphasis;
constexpr double kMaxBandwidth = 700.0;  // Hz。これより広い根は山とみなさない
constexpr double kHoldSeconds = 0.150;
constexpr double kGlideSeconds = 0.050;
constexpr double kSmoothSeconds = 0.020;
constexpr double kJumpSemitones = 3.0;   // 追いかけていた値から 1 フレームでこれ以上跳んだら、2 フレーム続くまで受け入れない
constexpr double kF4OverF3 = 3500.0 / 2700.0;
// F1・F2 が 1 つにまとまった山の扱い
constexpr double kMergeLo = 550.0, kMergeHi = 1300.0, kMergeMaxBw = 400.0, kMergeRatio = 1.3, kMergePenaltyBw = 300.0;
constexpr int kMaxPeaks = 32;
// 根の求め方（デュラン・ケルナー法）: 反復の上限、収束とみなす動き、回しきったときに使ってよい動き（単位円の上で 1e-6 は
// 16kHz で約 0.003Hz。ふつうは 6〜8 回で 1e-9 を下回る）
constexpr int kMaxIterations = 80;
constexpr double kConvergedStep = 1.0e-9, kUsableStep = 1.0e-6;

} // namespace

void FormantTracker::prepare (float sampleRate, float hopSeconds)
{
    fs = sampleRate;
    hop = hopSeconds;
    window = static_cast<int> (std::lround (0.025 * fs));
    order = std::clamp (static_cast<int> (std::lround (fs / 1000.0)) + 2, 12, FormantFrame::kMaxLpcOrder);

    hamming.resize (static_cast<size_t> (window));
    for (int i = 0; i < window; ++i)
        hamming[static_cast<size_t> (i)] = 0.54 - 0.46 * std::cos (2.0 * kPi * i / (window - 1));
    buf.assign (static_cast<size_t> (window), 0.0);
    autoc.assign (static_cast<size_t> (order + 1), 0.0);
    lpc.assign (static_cast<size_t> (order + 1), 0.0);
    tmp.assign (static_cast<size_t> (order + 1), 0.0);
    roots.assign (static_cast<size_t> (order), C {});
    reset ({ 500.0f, 1400.0f, 2700.0f, 3500.0f });
}

void FormantTracker::reset (const std::array<float, 4>& anchors)
{
    for (int i = 0; i < 4; ++i)
    {
        value[static_cast<size_t> (i)] = anchors[static_cast<size_t> (i)];
        missing[static_cast<size_t> (i)] = std::numeric_limits<int>::max() / 2;
        lastRaw[static_cast<size_t> (i)] = anchors[static_cast<size_t> (i)];
        jumpCount[static_cast<size_t> (i)] = 0;
        pendingRaw[static_cast<size_t> (i)] = anchors[static_cast<size_t> (i)];
        glideFrom[static_cast<size_t> (i)] = anchors[static_cast<size_t> (i)];
        prevTracked[static_cast<size_t> (i)] = false;
    }
    rootsValid = false;
}

// 高域強調、ハミング窓、自己相関、レビンソン・ダービン
bool FormantTracker::computeLpc (const float* x)
{
    double prev = x[0];
    for (int i = 0; i < window; ++i)
    {
        const double v = x[i] - kPreEmphasis * (i > 0 ? prev : x[0]);
        prev = x[i];
        buf[static_cast<size_t> (i)] = v * hamming[static_cast<size_t> (i)];
    }
    for (int k = 0; k <= order; ++k)
    {
        double s = 0.0;
        for (int i = k; i < window; ++i)
            s += buf[static_cast<size_t> (i)] * buf[static_cast<size_t> (i - k)];
        autoc[static_cast<size_t> (k)] = s;
    }
    if (autoc[0] <= 1.0e-12)
        return false;
    autoc[0] *= 1.0 + 1.0e-9; // 計算の安定のため、ごくわずかに白色雑音を足す

    std::fill (lpc.begin(), lpc.end(), 0.0);
    lpc[0] = 1.0;
    double err = autoc[0];
    for (int i = 1; i <= order; ++i)
    {
        double acc = autoc[static_cast<size_t> (i)];
        for (int j = 1; j < i; ++j)
            acc += lpc[static_cast<size_t> (j)] * autoc[static_cast<size_t> (i - j)];
        const double k = -acc / err;
        for (int j = 0; j <= i; ++j)
            tmp[static_cast<size_t> (j)] = lpc[static_cast<size_t> (j)];
        for (int j = 1; j < i; ++j)
            lpc[static_cast<size_t> (j)] = tmp[static_cast<size_t> (j)] + k * tmp[static_cast<size_t> (i - j)];
        lpc[static_cast<size_t> (i)] = k;
        err *= 1.0 - k * k;
        if (err <= 0.0)
            return false;
    }
    return true;
}

// デュラン・ケルナー法で z^p + a1 z^(p-1) + ... + ap の根を求める（前のフレームの根から始める）。使える根が求まったら true
bool FormantTracker::findRoots()
{
    const int p = order;
    if (! rootsValid)
        for (int k = 0; k < p; ++k)
            roots[static_cast<size_t> (k)] = std::polar (0.9, 2.0 * kPi * k / p + 0.4);

    auto poly = [this, p] (C z)
    {
        C v = 1.0;
        for (int j = 1; j <= p; ++j)
            v = v * z + lpc[static_cast<size_t> (j)];
        return v;
    };

    bool converged = false;
    double lastStep = 0.0;
    for (int iter = 0; iter < kMaxIterations && ! converged; ++iter)
    {
        double maxStep = 0.0;
        for (int k = 0; k < p; ++k)
        {
            const C zk = roots[static_cast<size_t> (k)];
            C den = 1.0;
            for (int j = 0; j < p; ++j)
                if (j != k)
                    den *= zk - roots[static_cast<size_t> (j)];
            if (std::abs (den) < 1.0e-300)
                den = 1.0e-12;
            const C step = poly (zk) / den;
            roots[static_cast<size_t> (k)] = zk - step;
            maxStep = std::max (maxStep, std::abs (step));
        }
        converged = maxStep < kConvergedStep;
        lastStep = maxStep;
    }
    bool finite = true;
    for (const auto& r : roots)
        if (! std::isfinite (r.real()) || ! std::isfinite (r.imag()))
            finite = false;
    // 回しきっても kConvergedStep に届かなかったときは、最後の動きが kUsableStep 未満なら使う（山の位置には十分な精度。
    // 前はフレーム全体を捨てていた）。どちらにしても、値が有限なら次のフレームはこの根から始める（初めからやり直さない）
    rootsValid = finite;
    return finite && (converged || lastStep < kUsableStep);
}

void FormantTracker::analyze (const float* x, bool usable, const std::array<float, 4>& anchors, FormantFrame& out)
{
    Peak peaks[kMaxPeaks];
    int numPeaks = 0;
    // 1 つにまとまった山を分けた組（F1・F2 として一緒に使う）
    Peak splits[kMaxPeaks][2];
    int splitOf[kMaxPeaks];
    int numSplits = 0;

    bool found4 = false, found3 = false;
    std::array<double, 4> best {};

    if (usable && computeLpc (x))
    {
        for (int k = 0; k <= order; ++k)
            out.lpc[static_cast<size_t> (k)] = static_cast<float> (lpc[static_cast<size_t> (k)]);
        out.lpcOrder = order;
        out.lpcValid = true;
        if (findRoots())
        {
            for (const auto& r : roots)
            {
                if (r.imag() <= 0.0 || numPeaks >= kMaxPeaks)
                    continue;
                const double f = std::arg (r) * fs / (2.0 * kPi);
                const double bw = -std::log (std::abs (r)) * fs / kPi;
                if (f < 150.0 || f > fs * 0.5 - 200.0 || bw >= kMaxBandwidth || bw <= 0.0)
                    continue;
                peaks[numPeaks++] = { f, bw };
            }
            std::sort (peaks, peaks + numPeaks, [] (const Peak& a, const Peak& b) { return a.f < b.f; });
            for (int i = 0; i < numPeaks; ++i)
            {
                if (peaks[i].f >= kMergeLo && peaks[i].f <= kMergeHi && peaks[i].bw < kMergeMaxBw && numSplits < kMaxPeaks)
                {
                    splits[numSplits][0] = { peaks[i].f / kMergeRatio, peaks[i].bw + kMergePenaltyBw };
                    splits[numSplits][1] = { peaks[i].f * kMergeRatio, peaks[i].bw + kMergePenaltyBw };
                    splitOf[numSplits] = i;
                    ++numSplits;
                }
            }

            auto cost = [this] (int k, const Peak& p)
            {
                const auto& range = kFormantRanges[static_cast<size_t> (k)];
                if (p.f < range.lo || p.f > range.hi)
                    return std::numeric_limits<double>::infinity();
                double c = std::abs (std::log (p.f / range.target)) + p.bw / 1000.0;
                if (prevTracked[static_cast<size_t> (k)])
                    c += 2.0 * std::abs (std::log (p.f / value[static_cast<size_t> (k)]));
                return c;
            };

            double bestCost4 = std::numeric_limits<double>::infinity();
            double bestCost3 = std::numeric_limits<double>::infinity();
            std::array<double, 4> best3 {};

            // F3・F4 を、index より上の山から選ぶ（exclude の山は使わない）
            auto chooseUpper = [&] (double c12, double f1, double f2, int start, int exclude)
            {
                for (int k = start; k < numPeaks; ++k)
                {
                    if (k == exclude || peaks[k].f <= f2)
                        continue;
                    const double c3 = c12 + cost (2, peaks[k]);
                    if (! std::isfinite (c3))
                        continue;
                    if (c3 < bestCost3)
                    {
                        bestCost3 = c3;
                        best3 = { f1, f2, peaks[k].f, 0.0 };
                    }
                    for (int l = k + 1; l < numPeaks; ++l)
                    {
                        if (l == exclude)
                            continue;
                        const double c4 = c3 + cost (3, peaks[l]);
                        if (c4 < bestCost4)
                        {
                            bestCost4 = c4;
                            best = { f1, f2, peaks[k].f, peaks[l].f };
                        }
                    }
                }
            };

            for (int i = 0; i < numPeaks; ++i)
            {
                const double c1 = cost (0, peaks[i]);
                if (! std::isfinite (c1))
                    continue;
                for (int j = i + 1; j < numPeaks; ++j)
                {
                    const double c12 = c1 + cost (1, peaks[j]);
                    if (std::isfinite (c12))
                        chooseUpper (c12, peaks[i].f, peaks[j].f, j + 1, -1);
                }
            }
            for (int s = 0; s < numSplits; ++s)
            {
                const double c12 = cost (0, splits[s][0]) + cost (1, splits[s][1]);
                if (std::isfinite (c12))
                    chooseUpper (c12, splits[s][0].f, splits[s][1].f, 0, splitOf[s]);
            }

            found4 = std::isfinite (bestCost4);
            found3 = std::isfinite (bestCost3);
            if (! found4 && found3)
                best = best3;
        }
    }

    const double alpha = 1.0 - std::exp (-hop / kSmoothSeconds);
    const int holdFrames = static_cast<int> (std::lround (kHoldSeconds / hop));
    const int glideFrames = std::max (1, static_cast<int> (std::lround (kGlideSeconds / hop)));

    for (int k = 0; k < 4; ++k)
    {
        const auto uk = static_cast<size_t> (k);
        bool tracked = (found4 || found3) && (k < 3 || found4);
        double target = best[uk];
        if (k == 3 && ! found4 && found3)
        {
            // F4 だけ取れないときは、F3 の一定の比の位置に置く
            target = std::min (static_cast<double> (kFormantRanges[3].hi), best[2] * kF4OverF3);
            tracked = false;
            missing[uk] = 0;
            value[uk] = std::exp (std::log (value[uk]) + alpha * (std::log (target) - std::log (value[uk])));
            prevTracked[uk] = false;
            continue;
        }

        // 追いかけられないフレーム: kHoldSeconds は前の値を保ち、そのあと kGlideSeconds で目印へ戻す
        const auto lose = [&]
        {
            missing[uk] = std::min (missing[uk] + 1, holdFrames + glideFrames + 1); // 戻りきった後は数え続けない（あふれ防止）
            if (missing[uk] == holdFrames + 1)
                glideFrom[uk] = value[uk];
            if (missing[uk] > holdFrames)
            {
                const double t = std::min (1.0, static_cast<double> (missing[uk] - holdFrames) / glideFrames);
                value[uk] = std::exp (std::log (glideFrom[uk]) + t * (std::log (static_cast<double> (anchors[uk])) - std::log (glideFrom[uk])));
            }
        };

        // 飛び止め: 追いかけている途中で前のフレームから大きく跳んだら、次のフレームも同じ所（保留した値から
        // kJumpSemitones 未満）なら受け入れる（それまでは前の値を保つ）。違う所へ跳んだら、それを新しく保留する。
        // 保留が 2 フレーム以上続く（跳ぶ先が定まらない）ときは、追いかけられないフレームと同じく数える（前の値のまま固まらないように）
        if (tracked && prevTracked[uk] && std::abs (std::log2 (target / lastRaw[uk])) * 12.0 >= kJumpSemitones
            && ! (jumpCount[uk] > 0 && std::abs (std::log2 (target / pendingRaw[uk])) * 12.0 < kJumpSemitones))
        {
            jumpCount[uk] = std::min (jumpCount[uk] + 1, 2);
            pendingRaw[uk] = target;
            if (jumpCount[uk] >= 2)
            {
                lose();
                out.tracked[uk] = false;
            }
            else
                out.tracked[uk] = true;
            continue;
        }
        if (tracked)
        {
            jumpCount[uk] = 0;
            lastRaw[uk] = target;
            const bool wasHeld = missing[uk] <= holdFrames;
            if (prevTracked[uk] || wasHeld)
                value[uk] = std::exp (std::log (value[uk]) + alpha * (std::log (target) - std::log (value[uk])));
            else
                value[uk] = target;
            missing[uk] = 0;
        }
        else
        {
            jumpCount[uk] = 0; // 追いかけられないフレームを挟んだら、保留した値は捨てる
            lose();
        }
        prevTracked[uk] = tracked;
        out.tracked[uk] = tracked;
    }
    out.tracked[3] = found4;
    for (int k = 0; k < 4; ++k)
        out.f[static_cast<size_t> (k)] = static_cast<float> (value[static_cast<size_t> (k)]);
}

} // namespace vcab::shift
