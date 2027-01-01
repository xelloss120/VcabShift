// PSOLA の断片を 1 つ作る: 窓をかけ、一律の倍率で伸縮し、一律でない動かし方なら包絡の差を補正する。
#pragma once

#include "Fft.h"
#include "SincTable.h"
#include "WarpMap.h"

#include <array>
#include <cstdint>
#include <vector>

namespace vcab::shift
{

class GrainMaker
{
public:
    // maxHalfIn: 元の断片の半分の長さの上限、maxHalfOut: 伸縮後の半分の長さの上限、maxLifter: 補正の包絡の残す長さの上限（どれも標本数）
    void prepare (double sampleRate, int maxHalfIn, int maxHalfOut, int maxLifter);

    // seg: 元の音（seg[centre] が断片の中心）。halfIn: 元の断片の半分の長さ（halfOut × ratio）。
    // ratio: 一律の倍率（> 1 で縮めてフォルマントを上げる）。warp: 一律でなければ補正に使う写像（一律なら nullptr）。
    // lifter: 包絡の残す長さ（標本数）。out: 2 × halfOut + 1 個。
    // key: 元の断片の時刻。前と同じ時刻・同じ長さなら、包絡を求め直さない（ピッチを上げると同じ元の断片を何度も使うため）。
    // stream: 流れの番号（0 = 有声、1 = 無声）。補正に使う包絡は、流れごとに前の断片の包絡と混ぜてならす。
    // powerWindow: 窓をハン窓の平方根にする（重ねる断片の中身が別物の音でも、重ねた強さの合計が一定になる）
    void make (const float* seg, int centre, float halfIn, int halfOut, float ratio,
               const WarpMap* warp, int lifter, float* out, int64_t key, int stream, bool powerWindow);

    // 遅延 0 のモード用: make の補正と同じ大きさの特性を、断片ではなく流れにかける最小位相の FIR（taps 個）で作る
    void makeCorrectionFir (const float* seg, int centre, float halfIn, float ratio, const WarpMap& warp, int lifter,
                            int64_t key, int stream, float* fir, int taps);

    // 使い回している包絡と、ならした包絡を捨てる（音の時刻を数え直すとき）
    void forgetEnvelope()
    {
        for (auto& st : envState)
            st = EnvState {};
    }

private:
    static constexpr int kZeroCrossings = 8;
    static constexpr int kTableRes = 256;

    double fs = 48000.0;
    Fft fft;
    SincTable<kZeroCrossings, kTableRes> kernel;
    std::vector<float> windowed;
    std::vector<Fft::Complex> spec, spec2;
    std::vector<float> envelope;          // 包絡（自然対数。FFT の区画ごと）

    // 流れごとの、ならした包絡（周波数の対数の上の格子）
    static constexpr int kEnvGrid = 256;
    struct EnvState
    {
        bool valid = false;               // key・n・lifter の包絡を求めてある
        int64_t key = 0;
        int n = 0, lifter = 0;
        bool smoothValid = false;
        std::array<float, kEnvGrid> smooth {};
    };
    std::array<EnvState, 2> envState {};
    float gridLo = 0.0f, gridStep = 1.0f; // 格子の log2(Hz) の始まりと刻み
    std::array<float, kEnvGrid> gridHz {}; // 格子の各点の周波数
    // FFT の区画ごとの「元の周波数」（写像の逆）と「一律に伸縮する前の周波数」の、包絡の格子の上の位置。
    // 写像・倍率・FFT の大きさが同じなら使い回す（区画ごとの対数の計算を省く）。
    // 流れごとに持つ（有声と無声は写像も断片の長さも違うので、1 つだと、両方の断片を作るつなぎの所で毎回作り直す）
    // targetPos は写像と FFT の大きさ、sourcePos は倍率と FFT の大きさだけで決まるので、別々に作り直す
    // （フォルマント追従では写像がフレームごとに変わるが、倍率はつまみを動かさない限り同じ）
    struct InverseTable
    {
        std::vector<float> targetPos, sourcePos;
        const WarpMap* warp = nullptr;
        unsigned version = 0;
        int targetSize = 0, sourceSize = 0;
        float ratio = 0.0f;
    };
    std::array<InverseTable, 2> inverseTables;

    float gridPos (float f) const;
    float envAtPos (const EnvState& st, float pos) const;
    float correctionAt (const EnvState& st, const InverseTable& inv, int b) const;
    const EnvState& updateEnvelope (const float* w, int n, int lifter, int64_t key, int stream);
    const InverseTable& updateTables (const WarpMap& warp, int stream, int mo, float ratio);
    void computeEnvelope (const float* w, int n, int lifter, int& m);
};

} // namespace vcab::shift
