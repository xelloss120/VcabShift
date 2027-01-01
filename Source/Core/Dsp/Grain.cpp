#include "Grain.h"
#include "MathConstants.h"

#include <algorithm>
#include <cmath>

namespace vcab::shift
{

namespace
{

// ハン窓の値 h の 1 乗・1/2 乗・1/4 乗（窓の分け方はこの 3 つだけなので、累乗の計算をしない）
float hannPower (float h, int quarters)
{
    switch (quarters)
    {
        case 4: return h;
        case 2: return std::sqrt (h);
        default: return std::sqrt (std::sqrt (h));
    }
}
// ハン窓（u は中心からの離れ。±1 で 0）
float hannAt (float u)
{
    return 0.5f * (1.0f + std::cos (static_cast<float> (kPi) * u));
}
constexpr float kMaxCorrection = 2.0723266f;  // ±18dB（自然対数の振幅）
constexpr double kSmoothSeconds = 0.015;      // 補正に使う包絡をならす時定数
constexpr double kSmoothGapSeconds = 0.050;   // これより空いたら、前の包絡と混ぜない
constexpr float kGridLowHz = 40.0f;
constexpr int kMinEnvelopeFft = 512;
} // namespace

void GrainMaker::prepare (double sampleRate, int maxHalfIn, int maxHalfOut, int maxLifter)
{
    fs = sampleRate;
    const int maxIn = 2 * maxHalfIn + 1;
    const int maxOut = 2 * maxHalfOut + 1 + 2 * maxLifter;
    const int n = std::max ({ Fft::nextPow2 (maxIn), Fft::nextPow2 (maxOut), kMinEnvelopeFft });
    fft.prepare (n);
    spec.assign (static_cast<size_t> (n), {});
    spec2.assign (static_cast<size_t> (n), {});
    envelope.assign (static_cast<size_t> (n / 2 + 1), 0.0f);
    for (auto& t : inverseTables)
    {
        t.targetPos.assign (static_cast<size_t> (n / 2 + 1), 0.0f);
        t.sourcePos.assign (static_cast<size_t> (n / 2 + 1), 0.0f);
        t.warp = nullptr;
        t.targetSize = t.sourceSize = 0; // 標本化周波数が変わると周波数の並びも変わるので、どちらも作り直させる
    }
    gridLo = std::log2 (kGridLowHz);
    gridStep = (static_cast<float> (std::log2 (fs * 0.5)) - gridLo) / static_cast<float> (kEnvGrid - 1);
    for (int g = 0; g < kEnvGrid; ++g)
        gridHz[static_cast<size_t> (g)] = std::exp2 (gridLo + gridStep * static_cast<float> (g));
    forgetEnvelope();
    // 伸縮の補間は、元の断片の両側に補間の幅（倍率 4 で 32 標本）が要る
    windowed.assign (static_cast<size_t> (maxIn + 2 * (kZeroCrossings * 4 + 2)), 0.0f);
}

float GrainMaker::gridPos (float f) const
{
    return std::clamp ((std::log2 (std::max (f, 1.0f)) - gridLo) / gridStep, 0.0f, static_cast<float> (kEnvGrid - 1));
}

float GrainMaker::envAtPos (const EnvState& st, float pos) const
{
    const int i = std::min (static_cast<int> (pos), kEnvGrid - 2);
    const float t = pos - static_cast<float> (i);
    return st.smooth[static_cast<size_t> (i)] + t * (st.smooth[static_cast<size_t> (i + 1)] - st.smooth[static_cast<size_t> (i)]);
}

// FFT の区画 b にかける補正（自然対数）: 狙いの包絡（写像で動かしたもの）と、一律に伸縮した包絡の差
float GrainMaker::correctionAt (const EnvState& st, const InverseTable& inv, int b) const
{
    return std::clamp (envAtPos (st, inv.targetPos[static_cast<size_t> (b)]) - envAtPos (st, inv.sourcePos[static_cast<size_t> (b)]),
                       -kMaxCorrection, kMaxCorrection);
}

// 窓をかけた断片の包絡（ケプストラムで、lifter 標本より先を落とす）。m に FFT の大きさを返す
void GrainMaker::computeEnvelope (const float* w, int n, int lifter, int& m)
{
    m = std::max (Fft::nextPow2 (n), kMinEnvelopeFft);
    std::fill (spec.begin(), spec.begin() + m, Fft::Complex {});
    for (int i = 0; i < n; ++i)
        spec[static_cast<size_t> (i)] = w[i];
    fft.transform (spec.data(), m, false);

    float peak = 0.0f;
    for (int b = 0; b <= m / 2; ++b)
        peak = std::max (peak, std::abs (spec[static_cast<size_t> (b)]));
    const float floor = std::max (peak * 1.0e-5f, 1.0e-12f); // 100dB 下で止める
    for (int b = 0; b < m; ++b)
        spec[static_cast<size_t> (b)] = std::log (std::max (std::abs (spec[static_cast<size_t> (b)]), floor));

    fft.transform (spec.data(), m, true); // ケプストラム（1/m は後でまとめて掛ける）
    const int q = std::clamp (lifter, 2, m / 2 - 1);
    const int taper = std::max (1, q / 4);
    for (int i = 0; i < m; ++i)
    {
        const int k = i <= m / 2 ? i : m - i;
        float g = 0.0f;
        if (k <= q - taper)
            g = 1.0f;
        else if (k < q)
            g = 0.5f * (1.0f + std::cos (static_cast<float> (kPi) * static_cast<float> (k - (q - taper)) / static_cast<float> (taper)));
        spec[static_cast<size_t> (i)] *= g / static_cast<float> (m);
    }
    fft.transform (spec.data(), m, false);
    for (int b = 0; b <= m / 2; ++b)
        envelope[static_cast<size_t> (b)] = spec[static_cast<size_t> (b)].real();
}

// 流れの包絡を、この断片（窓をかけた音）のもので更新する
const GrainMaker::EnvState& GrainMaker::updateEnvelope (const float* w, int n, int lifter, int64_t key, int stream)
{
    EnvState& st = envState[static_cast<size_t> (stream)];
    if (! st.valid || key != st.key || n != st.n || lifter != st.lifter)
    {
        int m = 0;
        computeEnvelope (w, n, lifter, m);
        const double gap = static_cast<double> (key - st.key);
        const bool blend = st.smoothValid && gap > 0.0 && gap <= kSmoothGapSeconds * fs;
        const float a = blend ? static_cast<float> (std::exp (-gap / (kSmoothSeconds * fs))) : 0.0f;
        for (int g = 0; g < kEnvGrid; ++g)
        {
            const float f = gridHz[static_cast<size_t> (g)];
            const float pos = std::min (f * static_cast<float> (m) / static_cast<float> (fs), static_cast<float> (m / 2) - 1.001f);
            const int i = static_cast<int> (pos);
            const float t = pos - static_cast<float> (i);
            const float e = envelope[static_cast<size_t> (i)] + t * (envelope[static_cast<size_t> (i + 1)] - envelope[static_cast<size_t> (i)]);
            auto& sm = st.smooth[static_cast<size_t> (g)];
            sm = a * sm + (1.0f - a) * e;
        }
        st.smoothValid = true;
        st.valid = true;
        st.key = key;
        st.n = n;
        st.lifter = lifter;
    }
    return st;
}

// FFT の区画ごとの、包絡の格子の上の位置を用意する
const GrainMaker::InverseTable& GrainMaker::updateTables (const WarpMap& warp, int stream, int mo, float ratio)
{
    InverseTable& inv = inverseTables[static_cast<size_t> (stream)];
    if (&warp != inv.warp || warp.version() != inv.version || mo != inv.targetSize)
    {
        int hint = 0;
        for (int b = 0; b <= mo / 2; ++b)
        {
            const float f = static_cast<float> (b) * static_cast<float> (fs) / static_cast<float> (mo);
            inv.targetPos[static_cast<size_t> (b)] = gridPos (warp.inverse (f, &hint));
        }
        inv.warp = &warp;
        inv.version = warp.version();
        inv.targetSize = mo;
    }
    if (mo != inv.sourceSize || ratio != inv.ratio)
    {
        for (int b = 0; b <= mo / 2; ++b)
        {
            const float f = static_cast<float> (b) * static_cast<float> (fs) / static_cast<float> (mo);
            inv.sourcePos[static_cast<size_t> (b)] = gridPos (f / ratio);
        }
        inv.sourceSize = mo;
        inv.ratio = ratio;
    }
    return inv;
}

void GrainMaker::makeCorrectionFir (const float* seg, int centre, float halfIn, float ratio, const WarpMap& warp, int lifter,
                                    int64_t key, int stream, float* fir, int taps)
{
    // make の補正と同じ窓（ハン窓の平方根）・同じ包絡・同じ差を使い、位相だけを最小位相にする
    const int hi = static_cast<int> (std::ceil (halfIn)), n = 2 * hi + 1;
    float* w = windowed.data();
    for (int j = -hi; j <= hi; ++j)
    {
        const float u = static_cast<float> (j) / halfIn;
        w[hi + j] = std::abs (u) < 1.0f ? seg[centre + j] * std::sqrt (hannAt (u)) : 0.0f;
    }
    const EnvState& st = updateEnvelope (w, n, lifter, key, stream);
    const int m = std::min (std::max (Fft::nextPow2 (4 * taps), kMinEnvelopeFft), static_cast<int> (spec2.size()));
    const InverseTable& inv = updateTables (warp, stream, m, ratio);
    for (int b = 0; b <= m / 2; ++b)
    {
        const float c = correctionAt (st, inv, b);
        spec2[static_cast<size_t> (b)] = c;
        if (b > 0 && b < m / 2)
            spec2[static_cast<size_t> (m - b)] = c;
    }
    // 対数の大きさのケプストラムを、時刻 0 より後ろへ折り返すと最小位相になる
    fft.transform (spec2.data(), m, true);
    const float scale = 1.0f / static_cast<float> (m);
    for (int i = 0; i < m; ++i)
        spec2[static_cast<size_t> (i)] = spec2[static_cast<size_t> (i)].real() * scale * (i == 0 || i == m / 2 ? 1.0f : i < m / 2 ? 2.0f : 0.0f);
    fft.transform (spec2.data(), m, false);
    for (int b = 0; b < m; ++b)
        spec2[static_cast<size_t> (b)] = std::exp (spec2[static_cast<size_t> (b)]);
    fft.transform (spec2.data(), m, true);
    const int fadeFrom = taps * 3 / 4;
    for (int i = 0; i < taps; ++i)
    {
        const float fade = i < fadeFrom ? 1.0f : 0.5f * (1.0f + std::cos (static_cast<float> (kPi) * static_cast<float> (i - fadeFrom) / static_cast<float> (taps - fadeFrom))); // 終わりの 1/4 でなめらかに 0 へ
        fir[i] = spec2[static_cast<size_t> (i)].real() * scale * fade;
    }
}

void GrainMaker::make (const float* seg, int centre, float halfIn, int halfOut, float ratio,
                       const WarpMap* warp, int lifter, float* out, int64_t key, int stream, bool powerWindow)
{
    // 窓をかけた元の断片（補間の幅の分だけ、両側を 0 で埋める）。最後に断片にかかる窓は、ハン窓（powerWindow ならその平方根）。
    // 補正をかけるときは、その窓の平方根を補正の前と後に 1 回ずつかける（補正でにじんだ端を 0 に戻すため）
    const bool split = warp != nullptr;
    // 窓 = ハン窓の何乗か（4 分の何乗かで表す。前にかける分、後にかける分）
    const int finalQuarters = powerWindow ? 2 : 4;
    const int preQuarters = split ? finalQuarters / 2 : finalQuarters;
    const int postQuarters = finalQuarters / 2;
    const int pad = static_cast<int> (std::ceil (kZeroCrossings * std::max (1.0f, ratio))) + 2;
    const int hi = static_cast<int> (std::ceil (halfIn));
    const int n = 2 * hi + 1;
    float* w = windowed.data();
    std::fill (w, w + n + 2 * pad, 0.0f);
    for (int j = -hi; j <= hi; ++j)
    {
        const float u = static_cast<float> (j) / halfIn;
        if (std::abs (u) < 1.0f)
        {
            w[pad + hi + j] = seg[centre + j] * hannPower (hannAt (u), preQuarters);
        }
    }

    // 伸縮（縮めるときは、帯域を 1/ratio に絞った sinc で補間する）
    const float scale = std::max (1.0f, ratio);
    const float gain = 1.0f / scale;
    const int width = static_cast<int> (std::ceil (kZeroCrossings * scale));
    const int no = 2 * halfOut + 1;
    for (int k = -halfOut; k <= halfOut; ++k)
    {
        const float u = static_cast<float> (k) * ratio;
        const int base = static_cast<int> (std::floor (u));
        float acc = 0.0f;
        for (int j = base - width + 1; j <= base + width; ++j)
        {
            const int idx = pad + hi + j;
            if (idx < 0 || idx >= n + 2 * pad)
                continue;
            acc += w[idx] * kernel.at (std::abs ((u - static_cast<float> (j)) / scale) * kTableRes);
        }
        out[k + halfOut] = acc * gain;
    }

    if (warp == nullptr)
        return;

    // 補正をかける（correctionAt）。包絡は、同じ流れの前の断片の包絡と混ぜてならす（断片ごとのばらつきで、補正の強弱がちらつかないように）
    const EnvState& st = updateEnvelope (w + pad, n, lifter, key, stream);
    const int lpad = std::max (lifter, 1);
    const int mo = Fft::nextPow2 (no + 2 * lpad);
    std::fill (spec2.begin(), spec2.begin() + mo, Fft::Complex {});
    for (int i = 0; i < no; ++i)
        spec2[static_cast<size_t> (lpad + i)] = out[i];
    fft.transform (spec2.data(), mo, false);

    const InverseTable& inv = updateTables (*warp, stream, mo, ratio);
    for (int b = 0; b <= mo / 2; ++b)
    {
        const float g = std::exp (correctionAt (st, inv, b));
        spec2[static_cast<size_t> (b)] *= g;
        if (b > 0 && b < mo / 2)
            spec2[static_cast<size_t> (mo - b)] *= g;
    }
    fft.transform (spec2.data(), mo, true);
    // 断片の外へ出る裾は捨てる（遅延を増やさないため）。端で途切れないよう、後の窓をかける
    for (int i = 0; i < no; ++i)
    {
        const float u = static_cast<float> (i - halfOut) / static_cast<float> (halfOut);
        out[i] = spec2[static_cast<size_t> (lpad + i)].real() / static_cast<float> (mo) * hannPower (hannAt (u), postQuarters);
    }
}

} // namespace vcab::shift
