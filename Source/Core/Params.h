// パラメータの唯一の定義。プラグインの設定、処理ツール、画面は、どれもこの表から作る。
#pragma once

#include <array>
#include <string>
#include <vector>

namespace vcab::shift
{

enum class P : int
{
    pitch,
    formant,
    unvoicedFormant,
    warpMode,
    f1Delta, f2Delta, f3Delta, f4Delta,
    f1Freq, f2Freq, f3Freq, f4Freq,
    aboveF4,
    uf1Delta, uf2Delta, uf3Delta, uf4Delta,
    unvoicedAboveF4,
    eqF0, eqF1, eqF2, eqF3, eqF4,
    eqUf1, eqUf2, eqUf3, eqUf4,
    pitchMin,
    pitchMax,
    inputChannel,
    // 高さに応じた可変（4.2）: 曲線の点（入力の高さ Hz と、つまみに足す半音）。ピッチとフォルマントで 4 つ分の枠（使うのは先頭から点の数だけ）
    vpHz1, vpHz2, vpHz3, vpHz4,
    vpSt1, vpSt2, vpSt3, vpSt4,
    vfHz1, vfHz2, vfHz3, vfHz4,
    vfSt1, vfSt2, vfSt3, vfSt4,
    vpTime, vfTime,
    vpCount, vfCount, // 使う点の数（先頭からこの数だけ使う）
    latencyMode,      // 遅延のモード（2.1）
    count
};

constexpr int kNumParams = static_cast<int> (P::count);

enum class ParamType { real, choice };

struct ParamInfo
{
    P id;
    const char* key;      // 保存とホストの識別に使う名前（変えない）
    const char* name;     // 画面に出す名前
    ParamType type;
    float minValue, maxValue, defaultValue;
    float step;           // 0 なら連続
    float skewCentre;     // 0 なら直線。そうでなければ、つまみの真ん中に来る値
    const char* unit;
    std::vector<const char*> choices;
    const char* help;     // ツールチップの説明
};

// 動かし方（一律 / F1〜F4 の点を声から追いかけた位置に置く / 決まった位置に置く）
enum class WarpMode : int { uniform, formants, bands };
// F4 より上の扱い
enum class AboveF4 : int { followF4, followUniform, original };
// 入力チャンネル
enum class InputChannel : int { automatic, ch1, ch2, average };
// 遅延のモード（2.1）: 標準（下限の周期 × 2 ＋ 先読み）/ 遅延 0（少し前の高さで、届いた音だけから作る）
enum class LatencyMode : int { standard, zero };

const std::vector<ParamInfo>& paramTable();
const ParamInfo& paramInfo (P id);

// F1〜F4 の目印と、追いかけの範囲（Hz）
struct FormantRange { float lo, hi, target; };
constexpr std::array<FormantRange, 4> kFormantRanges { { { 180.0f, 1100.0f, 500.0f },
                                                         { 550.0f, 3000.0f, 1500.0f },
                                                         { 1500.0f, 4000.0f, 2500.0f },
                                                         { 2500.0f, 5000.0f, 3500.0f } } };
constexpr float kMinAnchorRatio = 1.15f; // 目印どうしを離す倍率

// 高さに応じた可変の曲線（4.2）。点は 2〜4 つ（先頭から n 個を使う。並びは自由。使うときに高さの順に並べる）。
// 点の間は高さの対数の上で単調な 3 次補間（点を通り、はみ出さない。両端の傾きは 0）、両端より外は端の点の値
constexpr int kCurvePoints = 4, kCurveMinPoints = 2, kCurveDefaultPoints = 2;
constexpr std::array<float, kCurvePoints> kCurveDefaultHz { 120.0f, 300.0f, 160.0f, 200.0f };
struct Curve
{
    std::array<float, kCurvePoints> hz = kCurveDefaultHz;
    std::array<float, kCurvePoints> st {}; // 半音（つまみに足す分）
    int n = kCurveDefaultPoints;           // 使う点の数
    bool flat() const
    {
        for (int i = 0; i < n; ++i)
            if (st[static_cast<size_t> (i)] != 0.0f)
                return false;
        return true;
    }
    float at (float f) const; // 入力の高さ f（Hz）での値（半音）
    bool operator== (const Curve& o) const { return hz == o.hz && st == o.st && n == o.n; }
};

// 処理に渡す設定（パラメータの値を型の付いた形にしたもの）。
// ここの初期値は、fromValues で上書きするまでの仮の値（表の初期値と同じにしておく。Params.cpp の assert で確かめている）
struct Settings
{
    float pitch = 12.0f;   // 半音
    float formant = 6.0f;  // 半音
    float unvoicedFormant = 6.0f; // 無声音の分（半音。有声音のフォルマントのつまみの代わりに使う）
    std::array<float, 4> unvoicedDelta { 0.0f, 0.0f, 0.0f, 0.0f }; // 無声音の F1〜F4 の差（半音。位置は有声と同じ）
    AboveF4 unvoicedAboveF4 = AboveF4::followF4;
    WarpMode warpMode = WarpMode::formants;
    std::array<float, 4> delta { 0.0f, 0.0f, 0.0f, 0.0f };          // 半音
    std::array<float, 4> anchor { 500.0f, 1400.0f, 2700.0f, 3500.0f }; // Hz
    AboveF4 aboveF4 = AboveF4::followF4;
    // 声に追従する EQ（dB）。有声は 基音・F1〜F4、無声は F1〜F4（位置はどれも動かした後）
    std::array<float, 5> eq { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    std::array<float, 4> unvoicedEq { 0.0f, 0.0f, 0.0f, 0.0f };
    float pitchMin = 80.0f; // Hz
    float pitchMax = 600.0f;
    InputChannel inputChannel = InputChannel::automatic;
    // 高さに応じた可変（4.2）。高さが取れないフレームでは 0（つまみのとおり）へ向かう。どれも時定数（ms）でならす
    Curve pitchCurve, formantCurve;
    float pitchCurveTime = 30.0f, formantCurveTime = 30.0f;
    LatencyMode latencyMode = LatencyMode::standard;

    static Settings fromValues (const std::array<float, kNumParams>& v);
};

std::array<float, kNumParams> defaultValues();

} // namespace vcab::shift
