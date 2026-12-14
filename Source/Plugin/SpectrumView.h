// 入出力のスペクトルと、フォルマントの動く量の線（または声に追従する EQ の線）を重ねたグラフ。「可変」では、高さに応じた可変の曲線を出す。
// 表示の切り替え（可変 / 追従 / EQ）は、画面の操作の帯のボタン（PluginEditor）から setView で選ぶ。
// 追従: 縦軸は左がスペクトルの大きさ（dB）、右がフォルマントのつまみからの差（半音）。F1〜F4 の点は可変の EQ のようにドラッグで動かす。
//   有声（桃の線と丸）と無声（緑の線とひし形）を重ねて出す。無声の点は位置が有声と同じなので、重ならないよう少し右にずらして描き、上下だけ動かす。
// EQ: 右の縦軸は EQ の量（dB）。有声は 基音・F1〜F4 の丸、無声は F1〜F4 のひし形。位置は動かした後（出力の山の所）で、上下だけ動かす。
#pragma once

#include "PluginProcessor.h"
#include "Dsp/Fft.h"
#include "Dsp/WarpMap.h"

#include <juce_gui_basics/juce_gui_basics.h>

class SpectrumView : public juce::Component,
                     public juce::SettableTooltipClient,
                     private juce::Timer
{
public:
    explicit SpectrumView (VcabShiftProcessor&);
    ~SpectrumView() override;

    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseDoubleClick (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;

    void setView (int view); // 0: 追従（フォルマントの動く量）、1: EQ、2: 可変
    int view() const { return proc.curveView ? 2 : proc.eqView ? 1 : 0; }

private:
    static constexpr int kFftSize = 4096;
    static constexpr float kMinDb = -96.0f, kMaxDb = 0.0f;
    static constexpr float kShiftRange = 12.0f; // 右の縦軸（つまみからの差 ±12 半音、EQ では ±12dB）
    static constexpr float kMinHz = 50.0f;

    VcabShiftProcessor& proc;
    vcab::shift::Fft fft;
    std::vector<float> window, inRing, outRing, inPow, outPow, inDb, outDb, pullBuf;
    int inRingPos = 0, outRingPos = 0; // 輪の、次に書く位置（一番古い標本の位置でもある）
    std::vector<vcab::shift::Fft::Complex> work;

    vcab::shift::WarpMap warp, warpU; // 有声、無声
    vcab::shift::Settings settings;
    std::array<bool, 4> tracked {};
    std::array<float, 4> eqCentreV {}, eqCentreU {}; // EQ の F1〜F4 の位置（動かした後）
    float lastF0 = 0.0f;  // 最後に有声だったときの入力の高さ（無声の間も、EQ の基音の点はそこに置く）
    bool voicedNow = false;

    // グラフの中の左上に重ねる部品。「追従」では動かし方・有声F4以降・無声F4以降、「可変」では時定数のつまみ
    void setupOverlayLabel (juce::Label&, const vcab::shift::ParamInfo&);
    // 「追従」のときに出す、動かし方・有声F4以降・無声F4以降
    std::array<juce::Label, 3> modeLabel;
    std::array<juce::ComboBox, 3> modeCombo;
    std::array<std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment>, 3> modeAttach;
    // 「可変」のときだけ出す、時定数のつまみ
    juce::Label vpTimeLabel, vfTimeLabel;
    juce::Slider vpTimeSlider { juce::Slider::LinearBar, juce::Slider::TextBoxLeft }, vfTimeSlider { juce::Slider::LinearBar, juce::Slider::TextBoxLeft };
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> vpTimeAttach, vfTimeAttach;

    enum class Drag { none, point };
    Drag drag = Drag::none;
    int dragPoint = -1;   // 追従: 0〜3 が有声の F1〜F4、4〜7 が無声の F1〜F4。EQ: 0 が基音、1〜4 が有声の F1〜F4、5〜8 が無声の F1〜F4
    int hoverPoint = -1;

    void timerCallback() override;
    void updateWarp();
    void computeSpectrum (const std::vector<float>& ring, int ringPos, std::vector<float>& power, std::vector<float>& db);

    juce::Rectangle<float> plotArea() const;
    float maxHz() const;
    float xForHz (float hz) const;
    float hzForX (float x) const;
    float yForDb (float db) const;
    float yForShift (float st) const;
    float shiftForY (float y) const;

    bool eqView() const { return proc.eqView && ! proc.curveView; }
    bool curveView() const { return proc.curveView; }

    // 「可変」のグラフ（4.2）: 横軸は入力の声の高さ（対数）、縦軸はつまみに足す半音（右の目盛りと同じ ±12）。
    // 点は 0〜3 がピッチ（橙の丸）、4〜7 が有声フォルマント（桃のひし形。重ならないよう少し右に描く）。どれも上下左右に動かす。
    // 使うのは曲線ごとに先頭から点の数（2〜4）だけ。何もないところの右クリックで足し（線が近いほうの曲線に）、点の右クリックで消す
    static constexpr float kCurveMinHz = 40.0f, kCurveMaxHz = 1000.0f;
    float xForCurveHz (float hz) const;
    float curveHzForX (float x) const;
    juce::Point<float> curvePointPos (int i) const;
    int hitCurvePoint (juce::Point<float> p) const;
    static vcab::shift::P curveHzParam (int i);
    static vcab::shift::P curveStParam (int i);
    float curvePointHz (int i) const;
    float curvePointSt (int i) const;
    bool curvePointUsed (int i) const;
    void addCurvePoint (bool formant, juce::Point<float> at);
    void removeCurvePoint (int i);
    void addCurvePointNear (juce::Point<float> at);
    void paintCurves (juce::Graphics&);
    bool pointsVisible() const;
    int numPoints() const { return eqView() ? 9 : 8; }
    bool unvoicedPoint (int i) const { return i >= (eqView() ? 5 : 4); }
    // 左右にも動かせる点（帯域固定のフォルマントの有声の点）
    bool movesSideways (int i) const { return ! eqView() && settings.warpMode == vcab::shift::WarpMode::bands && i < 4; }
    float pointHz (int i) const;
    juce::Point<float> pointPos (int i) const;
    int hitPoint (juce::Point<float> p) const;

    void setParam (vcab::shift::P id, float v);
    void begin (vcab::shift::P id);
    void end (vcab::shift::P id);
    static vcab::shift::P freqId (int i) { return static_cast<vcab::shift::P> (static_cast<int> (vcab::shift::P::f1Freq) + i); }
    // 点の番号から、操作するパラメータと、その今の値
    vcab::shift::P pointParam (int i) const;
    float pointValue (int i) const;
    // 右の目盛りの上で、値 0 の点が来る高さ（フォルマントの無声は 無声フォルマント − フォルマント、ほかは 0）
    float pointOffset (int i) const { return ! eqView() && i >= 4 ? settings.unvoicedFormant - settings.formant : 0.0f; }
};
