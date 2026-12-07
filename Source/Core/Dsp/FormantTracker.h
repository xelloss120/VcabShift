// F1〜F4 の追いかけ。約 16kHz に落とした音の 25ms の窓から LPC を求め、根から山を選ぶ。
// 追いかけられないときは 150ms 保ち、その後 50ms で目印へ戻る。1 フレームで大きく跳んだ値は、2 フレーム続くまで受け入れない。
#pragma once

#include <array>
#include <complex>
#include <vector>

namespace vcab::shift
{

struct FormantFrame
{
    std::array<float, 4> f { 500.0f, 1400.0f, 2700.0f, 3500.0f }; // Hz
    std::array<bool, 4> tracked { false, false, false, false };   // このフレームで追いかけられたか（画面の塗りつぶし）

    // このフレームの LPC（高域強調 0.97 をかけた音の、A(z) = 1 + a1 z^-1 + … + a_lpcOrder z^-lpcOrder）。有声の最初の印を探すのに使う。
    // 次数は落とした音の標本化周波数で決まる（16kHz で 18、14.7kHz で 17）ので、追いかけが使った次数をそのまま持つ
    static constexpr int kMaxLpcOrder = 24;
    std::array<float, kMaxLpcOrder + 1> lpc {};
    int lpcOrder = 0;
    bool lpcValid = false;
};

constexpr double kLpcPreEmphasis = 0.97;

class FormantTracker
{
public:
    // fs: 受け取る音の標本化周波数、hopSeconds: フレームの間隔
    void prepare (float fs, float hopSeconds);
    void reset (const std::array<float, 4>& anchors);

    int windowLength() const { return window; }

    // x: windowLength() 個の標本。usable: 声の区間か（有声で、小さすぎない）。
    // anchors: 追いかけられないときに戻る目印
    void analyze (const float* x, bool usable, const std::array<float, 4>& anchors, FormantFrame& out);

private:
    using C = std::complex<double>;
    struct Peak { double f, bw; };

    float fs = 16000.0f;
    float hop = 0.005f;
    int window = 400;
    int order = 18;

    std::vector<double> hamming, buf, autoc, lpc, tmp;
    std::vector<C> roots;
    bool rootsValid = false;             // roots が有限の値（次のフレームはここから始める）

    std::array<double, 4> value {};      // 今の値（Hz）
    std::array<int, 4> missing {};       // 追いかけられなかったフレームの数
    std::array<double, 4> glideFrom {};  // 目印へ戻り始めたときの値
    std::array<bool, 4> prevTracked {};
    std::array<double, 4> lastRaw {};    // 前のフレームで選んだ値（ならす前）
    std::array<int, 4> jumpCount {};     // 大きく跳んだ値を保留しているか（0 / 1 / 2 = 2 フレーム以上続けて保留）
    std::array<double, 4> pendingRaw {}; // 保留している跳んだ値

    bool computeLpc (const float* x);
    bool findRoots();
};

} // namespace vcab::shift
