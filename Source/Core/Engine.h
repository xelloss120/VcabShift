// 全体の処理: 入力チャンネルの選択 → 低い標本化周波数に落とす → 5ms ごとにピッチ検出と F1〜F4 の追いかけ
// → 印付け → TD-PSOLA（有声と無声の 2 つの流れを、10ms で等パワーにつなぐ）。
// 遅延は「探索下限の周期 × 2 ＋ ピッチ検出の先読み（2 フレーム、10ms）」。遅延 0 のモードでは 0（EngineLowLatency.cpp）。
#pragma once

#include "Params.h"
#include "Dsp/Fft.h"
#include "Dsp/FollowEq.h"
#include "Dsp/FormantTracker.h"
#include "Dsp/Grain.h"
#include "Dsp/MathConstants.h"
#include "Dsp/PitchDetector.h"
#include "Dsp/PitchRepair.h"
#include "Dsp/SincTable.h"
#include "Dsp/StreamFir.h"
#include "Dsp/WarpMap.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

namespace vcab::shift
{

// 画面に出す今の状態（音の処理のスレッドが書き、画面のスレッドが読む）
struct EngineStatus
{
    std::atomic<float> f0 { 0.0f };
    std::array<std::atomic<float>, 4> formant {};
    std::array<std::atomic<bool>, 4> tracked {};
    std::atomic<int> channel { 0 };
    // 高さに応じた可変（4.2）の、いまの量（半音。ならした後）
    std::atomic<float> curvePitch { 0.0f }, curveFormant { 0.0f };

    // 有声・無声の履歴（フレームごと。番号 % kVoicingHistory の位置に書く）。voicingCount はこれまでのフレームの数
    static constexpr int kVoicingHistory = 1024;
    std::array<std::atomic<bool>, kVoicingHistory> voicing {};
    std::atomic<int64_t> voicingCount { 0 };
};

class Engine
{
public:
    void prepare (double sampleRate, int maxBlockSize);
    void setSettings (const Settings& s);

    // in: numIn チャンネル、out: 処理した音（1 チャンネル）。
    // delayedInput が nullptr でなければ、選んだ入力を遅延の分だけ遅らせたものを書く（画面のスペクトル用）
    void process (const float* const* in, int numIn, float* out, int n, float* delayedInput = nullptr);

    int latencySamples() const { return latency; }
    double sampleRate() const { return fs; }
    const EngineStatus& status() const { return stat; }

    // 開発用の調整（prepare の前に呼ぶ。パラメータではない）
    struct Tuning
    {
        int pitchLookahead = 2;     // ピッチ検出の先読みのフレームの数（1 フレーム 5ms）
        float octaveJump = 0.001f;  // ピッチ検出の HMM の、1 フレームで 1 オクターブ跳ぶ確率（0.01 では速い抑揚の途中で 1 フレームだけ倍の高さへ跳んだ）
        bool voicingCues = true;    // 有声・無声の判定に、周期性以外の手がかり（帯域の比、音量）を使う
        float firstMargin = 0.05f;  // 1 周期目の優先（PitchDetector::setFirstPeriod）の深さの差と上限。差が 0 以下で使わない
        float firstLimit = 0.5f;
        PitchRepair::Tuning repair; // 決まった高さの手直し（「んー」の対策とガラガラ声の手当て）
    };
    void setTuning (const Tuning& t) { tuning = t; }

    // 開発用: 決まったフレームごとに { 窓の中心の時刻（秒）, 有声なら 1, 高さ（Hz） } を足す（音の処理のスレッドでは使わない）
    void setFrameLog (std::vector<std::array<float, 3>>* log) { frameLog = log; }
    // 開発用: 置いた印ごとに { 時刻（標本）, 周期（標本）, 有声なら 1, 相互相関の値（有声の始まりと無声は -2） } を足す
    void setMarkLog (std::vector<std::array<double, 4>>* log) { markLog = log; }
    // 開発用: 有声の断片ごとに { 出力の印の時刻, 使った元の印の時刻, 元の印の周期, 0 } を足す
    void setGrainLog (std::vector<std::array<double, 4>>* log) { grainLog = log; }
    // 開発用: 出力の標本ごとに { 有声の流れ, 無声の流れ, つなぎの角度（0 で無声だけ、π/2 で有声だけ） } を足す
    void setStreamLog (std::vector<std::array<float, 3>>* log) { streamLog = log; }
    // 開発用: ガラガラ声の手当ての判定ごとに { 時刻（秒）, 理由, 高さ, 有声からのフレーム数 } を足す（理由は PitchRepair::setLog）
    void setHoldLog (std::vector<std::array<float, 4>>* log) { repair.setLog (log); }
    // 開発用: 声の出だしで最初の有声の断片を遡って置くごとに { つなぎの始まりの時刻, 置いた（置こうとした）出力の時刻, 置けたら 1 } を足す
    void setBackfillLog (std::vector<std::array<double, 3>>* log) { backfillLog = log; }

    // 一律の倍率の範囲（これを超える分は補正で動かす）
    static constexpr float kMinRatio = 0.25f, kMaxRatio = 4.0f;

private:
    struct Frame
    {
        double centre = 0.0;  // 窓の中心の時刻（入力の標本の番号）
        bool voiced = false;
        float period = 0.0f;  // 標本数（元の標本化周波数）
        FormantFrame fm;
        float pitchShift = 0.0f, formantShift = 0.0f; // 高さに応じた可変（4.2）で、つまみに足す量（半音。ならした後）
    };
    struct Mark
    {
        int64_t t = 0;
        float period = 0.0f;
        bool voiced = false;
        int64_t ready = 0;    // この印が決まる入力の時刻（これより前の時点では使わない。ブロックの大きさで結果が変わらないように）
    };

    double fs = 48000.0;
    Settings settings;
    Tuning tuning;
    std::vector<std::array<float, 3>>* frameLog = nullptr;
    std::vector<std::array<double, 4>>* markLog = nullptr;
    std::vector<std::array<double, 4>>* grainLog = nullptr;
    std::vector<std::array<float, 3>>* streamLog = nullptr;
    std::vector<std::array<double, 3>>* backfillLog = nullptr;
    bool configured = false;

    // 長さ（標本数）
    int latency = 0, tMax = 0, hop = 0, unvoicedStep = 0, lifterUnvoiced = 0, lifterMax = 0, fadeSamples = 1;

    // 入力の輪
    std::vector<float> xRing;
    int64_t xMask = 0;
    int64_t inPos = 0;

    // 低い標本化周波数（フォルマントの追いかけとピッチ検出）
    int decim = 3;
    double fsd = 16000.0;
    std::vector<float> lowpass;
    int lpDelay = 0;
    std::vector<float> dRing;
    int64_t dMask = 0, dCount = 0;
    std::vector<float> scratch;

    PitchDetector detector;
    FormantTracker tracker;
    std::vector<Frame> frames;
    int64_t frameCount = 0;     // 決まったフレームの数（ピッチ検出の先読みの分だけ、分析したフレームより少ない）
    int64_t rawCount = 0;       // 分析した（窓をピッチ検出に渡した）フレームの数
    int64_t nextFrameAt = 0;    // 次のフレームを分析する入力の時刻
    int lag = 0;                // ピッチ検出の先読みのフレームの数（遅延 0 のモードでは 0）
    static constexpr int kPendingRing = 64;
    std::array<float, kPendingRing> pendingLevel {}; // 分析して、まだ決まっていないフレームの音量（dB）
    std::array<float, kPendingRing> pendingTilt {};  // 同じく、帯域の比の手がかり（-1〜1。正が声らしい）
    PitchRepair repair;
    std::vector<float> repairWin; // 決まったフレームの窓（PitchRepair に渡す）
    float levelPeak = -120.0f;
    float curvePitch = 0.0f, curveFormant = 0.0f; // 高さに応じた可変（4.2）の、ならした量（半音）
    float rawPeak = -120.0f;    // 分析した時点での、最近の一番大きい音（dB。有声・無声の手がかり用）
    Fft cueFft;
    std::vector<Fft::Complex> cueBuf;
    std::vector<float> cueWindow;
    int cueSize = 0;            // FFT の大きさ（ピッチ検出の窓の長さ以上の 2 のべき乗）

    static constexpr int kFrameRing = 1024;
    static constexpr int kMarkRing = 4096;
    std::vector<Mark> marks;    // 輪（番号 % kMarkRing の位置）
    int64_t markCount = 0;
    int64_t markCursor = 0;     // 有声の流れが今見ている印

    // 出力
    std::vector<float> accVoiced, accUnvoiced;
    int64_t accMask = 0;
    int64_t outPos = 0;
    double nextVoiced = 0.0, nextUnvoiced = 0.0;
    float theta = 0.0f;         // 有声の重み sin、無声の重み cos（0〜π/2）
    static constexpr float kHalfPi = static_cast<float> (kPi * 0.5);
    bool voicedRun = false;     // 有声の流れの、前の断片が有声だったか（声の出だしで、最初の断片を遡って置くため）

    GrainMaker grain;
    // 声に追従する EQ（有声の流れ: 基音・F1〜F4、無声の流れ: F1〜F4）。2 つの流れをつなぐ直前にかける
    FollowEq eqVoiced, eqUnvoiced;
    void updateEqTargets (const Frame& f);
    // 写像（0 = 有声、1 = 無声。無声はフォルマントのつまみの代わりに無声フォルマントを使う）。
    // 最後に作ったときの入力を持ち、同じなら作り直さない
    struct WarpCache
    {
        WarpMap map;
        bool valid = false;
        float formant = 0.0f;
        std::array<float, 4> delta {}, anchors {};
        AboveF4 above = AboveF4::followF4;
    };
    std::array<WarpCache, 2> warps;
    std::vector<float> seg, grainOut, corr, mono;

    // 入力チャンネルの自動の選択
    int channel = 0, channelTarget = 0;
    float chPower[2] { 0.0f, 0.0f };
    int otherLouderFor = 0;
    float chFade = 1.0f;        // 前のチャンネルから今のチャンネルへのつなぎ（1 で今だけ）
    int chPrev = 0;

    EngineStatus stat;

    // ---- 遅延 0 のモード（2.1。EngineLowLatency.cpp） ----
    // 入力を 1 標本入れるごとに、同じ時刻の出力を 1 標本出す。断片は作り置きせず、鳴っている断片の一覧から標本ごとに読む
    struct LiveGrain
    {
        double out = 0.0, in = 0.0;  // 出力の中心の時刻、元の音の中心の時刻
        double half = 1.0;           // 伸縮後の半分の長さ
        double ratio = 1.0;          // 伸縮の倍率
        bool powerWindow = false;    // 窓をハン窓の平方根にする
    };
    struct LowStream
    {
        static constexpr int kMaxGrains = 64;
        std::array<LiveGrain, kMaxGrains> grains;
        int count = 0;
        double next = 0.0;           // 次に置く断片の、出力の中心の時刻
        StreamFir correction;        // F1〜F4 の差などの補正（最小位相の FIR。フレームごとに求め直す）
    };
    // 有声の区間の、元の音の印
    struct LowVoicedRun
    {
        bool active = false;             // 有声の区間の中（印がある）
        std::array<double, 4> marks {};  // 新しいものが最後
        int markCount = 0;
        double period = 0.0;             // 印の間隔（直近 3 つの中央値）
        bool hasLastIn = false;          // 断片を 1 つ以上置いた
        double lastIn = 0.0;             // 前の断片が使った、元の音の中心の時刻
        double newest() const { return marks[static_cast<size_t> (markCount - 1)]; }
        void addMark (double t);
        double markBefore (double t) const;
    };
    static constexpr int kLowZeroCrossings = 8, kLowTableRes = 512; // 補間の幅（倍率 1 のときの、片側の標本数）と刻み
    SincTable<kLowZeroCrossings, kLowTableRes> lowKernel;
    std::array<LowStream, 2> lowStreams;    // 0 = 有声、1 = 無声
    LowVoicedRun lowRun;
    void prepareLowLatency();
    void resetLowLatency();
    void processLowLatency (float* out, int len, float* delayedInput);
    float lowLatencySample (int64_t t);
    static double lowCausalOffset (double ratio, double half);
    void lowPlaceMarks (const Frame& f);
    void lowScheduleVoiced (const Frame& f, int64_t t);
    void lowScheduleUnvoiced (const Frame& f, int64_t t);
    void lowUpdateCorrection (int stream, const Frame& f);
    float lowRead (double pos, double ratio) const;
    float lowRender (LowStream& s, int64_t t, bool audible);
    static void lowPush (LowStream& s, const LiveGrain& g);
    bool zeroLatency() const { return settings.latencyMode == LatencyMode::zero; }

    void configure();
    int standardLookahead() const { return std::clamp (tuning.pitchLookahead, 0, kPendingRing - 1); } // 標準のモードの先読み
    void processStandard (float* out, int len, float* delayedInput);
    void advanceFade (bool voiced);
    float mixStreams (float voiced, float unvoiced);
    void selectInput (const float* const* in, int numIn, int n, float* mono);
    void pushInput (float v);
    void analyzeFrame();
    void finalizeFrame (const PitchResult& pitch);
    void voicingCue (int windowLength, float levelDb, float& up, float& down);
    void placeMarks();
    // 印を 1 つ探す。入力がまだ足りなければ false（次のブロックでやり直す）。readyAt は、その印を決めるのに要る入力の時刻
    bool nextVoicedMark (const Mark& last, float period, int64_t& t, int64_t& readyAt, double& score);
    bool bestLag (int64_t base, int length, int lagLo, int lagHi, int& shift, double& score);
    bool firstVoicedMark (const Frame& f, int64_t from, int64_t& t, int64_t& readyAt);
    void synthesize (int64_t blockStart, int64_t blockEnd);
    void writeGrain (std::vector<float>& acc, double centreOut, int halfOut, int64_t from);
    bool startVoicedRun (int64_t o);
    // 元の音の centre ± half を seg に写す。無音なら false
    static constexpr float kSilentGrainPeak = 1.0e-6f; // これより小さければ無音とみなす（-120dBFS）
    bool loadSegment (int64_t centre, int half);
    bool makeGrain (int64_t centreIn, float halfIn, int halfOut, float ratio, const WarpMap* correction, int lifter, int stream, bool powerWindow);
    // 有声の断片の形: 一律の倍率、伸縮後と元の半分の長さ、補正の包絡の残す長さ
    struct VoicedShape
    {
        float ratio = 1.0f;
        double pitchRatio = 1.0; // ピッチの倍率（つまみ＋高さに応じた可変）。出力の印の間隔は 周期 / この値
        int halfOut = 0;
        float halfIn = 0.0f;
        int lifter = 0;
    };
    VoicedShape voicedShape (const Mark& m, const Frame& f);
    bool makeVoicedGrain (const Mark& m, const VoicedShape& s) { return makeGrain (m.t, s.halfIn, s.halfOut, s.ratio, correctionFor (0), s.lifter, 0, false); }
    Mark& markAt (int64_t i) { return marks[static_cast<size_t> (i % kMarkRing)]; }
    Frame& frameSlot (int64_t j) { return frames[static_cast<size_t> (j % kFrameRing)]; }
    const Frame& frameSlot (int64_t j) const { return frames[static_cast<size_t> (j % kFrameRing)]; }
    // t に一番近いフレーム。availInPos を渡すと、入力がその時刻まで届いた時点で分析済みのフレームに限る
    const Frame& frameAt (double t, int64_t availInPos = INT64_MAX) const;
    double frameCentre (int64_t j) const;      // j 番目のフレームの窓の中心の時刻
    int64_t nearestFrame (double t) const;     // 時刻 t に一番近いフレームの番号（frameAt が使うもの）
    int64_t inPosWhenKnown (double t) const;   // 時刻 t のフレームが決まる入力の時刻
    bool voicedThroughout (int64_t from, int64_t to, int64_t availInPos) const;
    bool anyVoiced (int64_t from, int64_t to, int64_t availInPos) const;
    // 声の終わりのつなぎで、有声の流れを延ばすときの元の印（最後に断片を作った有声の印）
    Mark tailMark {};
    float ratioFor (const Frame& f, int stream); // stream: 0 = 有声、1 = 無声
    // つまみに、高さに応じた可変（4.2）の分を足した量（半音。つまみの範囲 ±24 で止める）。フォルマントは有声の分（無声にはかけない）
    float pitchWithCurve (const Frame& f) const { return std::clamp (settings.pitch + f.pitchShift, -24.0f, 24.0f); }
    float formantWithCurve (const Frame& f) const { return std::clamp (settings.formant + f.formantShift, -24.0f, 24.0f); }
    double pitchRatioFor (const Frame& f) const { return std::exp2 (static_cast<double> (pitchWithCurve (f)) / 12.0); }
    int voicedLifter (double period) const { return std::min (static_cast<int> (std::lround (period * 0.5)), lifterMax); }
    // 無声の断片: 伸縮するか（しないなら、窓も切り出す位置もそのままで元に戻る）と、
    // 伸縮するときに切り出す位置を前へずらす量（0〜U/2。時刻から決まる乱数）
    static bool isStretched (float ratio) { return std::abs (ratio - 1.0f) > 1.0e-3f; }
    int64_t unvoicedJitter (int64_t centre) const
    {
        uint64_t h = static_cast<uint64_t> (centre) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
        return static_cast<int64_t> (h % static_cast<uint64_t> (unvoicedStep / 2 + 1));
    }
    const WarpMap* correctionFor (int stream) const { return warps[static_cast<size_t> (stream)].map.isUniform() ? nullptr : &warps[static_cast<size_t> (stream)].map; }

    float x (int64_t t) const { return t < 0 ? 0.0f : xRing[static_cast<size_t> (t & xMask)]; }
};

} // namespace vcab::shift
