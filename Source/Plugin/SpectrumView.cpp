#include "SpectrumView.h"
#include "EditorStyle.h"
#include "Dsp/FollowEq.h"

#include <cmath>
#include <tuple>

using namespace editor;

namespace
{
constexpr float kHitRadius = 11.0f;
constexpr float kPointRadius = 6.5f;
constexpr float kUnvoicedOffset = 13.0f; // 無声の点を、有声の点から右へずらして描く量（画素）
constexpr float kSmooth = 0.6f; // 前のフレームの重み（パワー）
// グラフの中の左上に重ねる部品（「追従」の選択欄、「可変」の時定数のつまみ）
constexpr int kOverlayInset = 6, kOverlayRow = 22, kOverlayStep = 26;
constexpr int kModeLabelWidth = 96, kComboExtra = 46; // 選択欄の、文字の幅に足す分（左右の余白と、右の矢印）
constexpr int kTimeLabelWidth = 180, kTimeWidth = 330;
} // namespace

SpectrumView::SpectrumView (VcabShiftProcessor& p) : proc (p)
{
    fft.prepare (kFftSize);
    window.resize (kFftSize);
    float sum = 0.0f;
    for (int i = 0; i < kFftSize; ++i)
    {
        window[static_cast<size_t> (i)] = 0.5f - 0.5f * std::cos (2.0f * juce::MathConstants<float>::pi * static_cast<float> (i) / kFftSize);
        sum += window[static_cast<size_t> (i)];
    }
    for (auto& w : window)
        w *= 2.0f / sum; // 振幅 1 の正弦波が 0dB になるように
    inRing.assign (kFftSize, 0.0f);
    outRing.assign (kFftSize, 0.0f);
    inPow.assign (kFftSize / 2 + 1, 0.0f);
    outPow.assign (kFftSize / 2 + 1, 0.0f);
    inDb.assign (kFftSize / 2 + 1, kMinDb);
    outDb.assign (kFftSize / 2 + 1, kMinDb);
    pullBuf.assign (SpectrumFifo::kSize, 0.0f);
    work.assign (kFftSize, {});

    // 「可変」の時定数のつまみ（グラフの中の左上）
    auto& apvts = proc.state();
    for (auto [label, slider, attach, id] : { std::tuple { &vpTimeLabel, &vpTimeSlider, &vpTimeAttach, vcab::shift::P::vpTime },
                                              std::tuple { &vfTimeLabel, &vfTimeSlider, &vfTimeAttach, vcab::shift::P::vfTime } })
    {
        const auto& info = vcab::shift::paramInfo (id);
        setupOverlayLabel (*label, info);
        slider->setTooltip (utf8 (info.help));
        *attach = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (apvts, info.key, *slider);
        addChildComponent (*label);
        addChildComponent (*slider);
    }

    // 「追従」の、動かし方・有声F4以降・無声F4以降（グラフの中の左上。EQ には関係しないので「EQ」には出さない）
    {
        const vcab::shift::P ids[] = { vcab::shift::P::warpMode, vcab::shift::P::aboveF4, vcab::shift::P::unvoicedAboveF4 };
        for (size_t k = 0; k < 3; ++k)
        {
            const auto& info = vcab::shift::paramInfo (ids[k]);
            auto& label = modeLabel[k];
            auto& combo = modeCombo[k];
            setupOverlayLabel (label, info);
            for (size_t i = 0; i < info.choices.size(); ++i)
                combo.addItem (utf8 (info.choices[i]), static_cast<int> (i) + 1);
            combo.setTooltip (utf8 (info.help));
            modeAttach[k] = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment> (apvts, info.key, combo);
            addChildComponent (label);
            addChildComponent (combo);
        }
    }

    setView (proc.curveView ? 2 : proc.eqView ? 1 : 0);
    updateWarp();
    startTimerHz (30);
}

void SpectrumView::setupOverlayLabel (juce::Label& label, const vcab::shift::ParamInfo& info)
{
    label.setText (utf8 (info.name), juce::dontSendNotification);
    label.setColour (juce::Label::textColourId, kText);
    label.setColour (juce::Label::backgroundColourId, kGraph.withAlpha (0.8f));
    label.setFont (juce::FontOptions (kFont - 2.0f));
    label.setTooltip (utf8 (info.help));
}

void SpectrumView::setView (int view)
{
    proc.curveView = view == 2;
    if (view < 2)
        proc.eqView = view == 1;
    const bool on = view == 1;
    for (size_t k = 0; k < 3; ++k)
    {
        modeLabel[k].setVisible (view == 0);
        modeCombo[k].setVisible (view == 0);
    }
    for (juce::Component* c : { static_cast<juce::Component*> (&vpTimeLabel), static_cast<juce::Component*> (&vpTimeSlider),
                                static_cast<juce::Component*> (&vfTimeLabel), static_cast<juce::Component*> (&vfTimeSlider) })
        c->setVisible (view == 2);
    hoverPoint = -1;
    if (view == 2)
    {
        setTooltip (utf8 ("入力の声の高さ（横軸）に応じて、ピッチと有声フォルマントのつまみに足す量（縦軸、半音）。\n"
                          "橙の線と丸: ピッチ。桃の線とひし形: 有声フォルマント（無声音にはかけません）。\n"
                          "点は上下左右にドラッグ。何もないところを右クリックで点を足し、点を右クリックで消します（2〜4 つ）。\n"
                          "点の間はなめらかな曲線で、両端より外は端の点の値です。ホイールで 0.5 半音ずつ。点のダブルクリックで 0 に戻します。\n"
                          "声の高さが取れないとき（無声音、黙っている間）は 0（つまみのとおり）へ戻ります。量は左上の時定数でならします。\n"
                          "青の点線: いまの入力の声の高さ。白い輪: いま実際に足している量（ならした後）。\n"
                          "薄い青の範囲: 声の高さを探す範囲（探索下限〜上限）。"));
        repaint();
        return;
    }
    // 追従と EQ に共通の、スペクトル・探す範囲・履歴の帯の説明（前と後ろ）
    const char* head = "青: 入力、橙: 出力のスペクトル（左の目盛り）。\n";
    const char* tail = "薄い青の範囲: 声の高さを探す範囲（探索下限〜上限）。\n"
                       "下端の帯: 直近 3 秒の有声（青）と無声（灰）。右端が今で、左へ流れます（周波数の目盛りとは関係ありません）。";
    const char* body = on
        ? "桃の線と丸: 有声音にかける EQ（右の目盛り、dB）。丸は左から、基音（出力の声の高さ）と、動かした後の F1〜F4 の山の所です。\n"
          "位置は声に合わせて左右に動き、上下にドラッグして持ち上げ（下げ）ます。幅は基音が 2/3 オクターブ、F1〜F4 が 1 オクターブです。\n"
          "両端の点（有声の基音と F4、無声の F1 と F4）は、下げるときだけ棚形になり、外側（基音・F1 は下、F4 は上）もまとめて下げます。\n"
          "緑の線とひし形: 無声音（さ行・は行などの息の音）にかける EQ。位置は無声音の F1〜F4 を動かした後（重ならないよう少し右に描いています）。\n"
          "白抜きの点: 声の高さや F1〜F4 を追いかけられていない（前の位置、または決まった位置のまま）。\n"
          "ホイールで 0.5dB ずつ。ダブルクリックで 0 に戻します。\n"
        : "桃の線と丸: 有声音で、周波数ごとに有声フォルマントのつまみからさらに動かす量（右の目盛り。0 はつまみのとおり）。\n"
          "緑の線とひし形: 無声音（さ行・は行などの息の音）の動く量。目盛りは桃の線と同じく、有声フォルマントのつまみからの差です\n"
          "（無声フォルマントが有声フォルマントより 3 半音小さければ、差 0 のひし形は -3 の高さに来ます。ひし形の数字は、無声フォルマントからの差）。\n"
          "F1〜F4 の丸を上下にドラッグ（左右は声に合わせて動きます）。動かし方が「帯域固定」のときは、上下左右にドラッグ。\n"
          "ひし形は上下だけ（位置は丸と同じで、重ならないよう少し右に描いています）。\n"
          "ホイールで 0.5 半音ずつ。ダブルクリックで 0 に戻します。\n"
          "左上: 動かし方・有声F4以降・無声F4以降（EQ には関係しません）。\n";
    setTooltip (utf8 (head) + utf8 (body) + utf8 (tail));
    repaint();
}

void SpectrumView::resized()
{
    // グラフの中の左上に重ねる部品（1 行目の位置。行ごとに kOverlayStep ずつ下へ）
    const auto a = plotArea();
    const auto origin = juce::Point<int> (juce::roundToInt (a.getX()) + kOverlayInset, juce::roundToInt (a.getY()) + kOverlayInset);
    auto placeRows = [&] (int width, int labelWidth, std::initializer_list<std::pair<juce::Component*, juce::Component*>> rows)
    {
        auto t = juce::Rectangle<int> (origin.x, origin.y, width, kOverlayRow);
        for (auto [label, control] : rows)
        {
            auto line = t;
            label->setBounds (line.removeFromLeft (labelWidth));
            control->setBounds (line);
            t.translate (0, kOverlayStep);
        }
    };
    // 「追従」の選択欄は、中の文字が切れない幅（3 つのうち広いほう）にそろえる
    const juce::Font font { juce::FontOptions (kFont) };
    int w = 0;
    for (auto& c : modeCombo)
        for (int i = 0; i < c.getNumItems(); ++i)
            w = std::max (w, juce::roundToInt (juce::GlyphArrangement::getStringWidth (font, c.getItemText (i))));
    placeRows (kModeLabelWidth + w + kComboExtra, kModeLabelWidth,
               { { &modeLabel[0], &modeCombo[0] }, { &modeLabel[1], &modeCombo[1] }, { &modeLabel[2], &modeCombo[2] } });
    placeRows (kTimeWidth, kTimeLabelWidth, { { &vpTimeLabel, &vpTimeSlider }, { &vfTimeLabel, &vfTimeSlider } });
}

SpectrumView::~SpectrumView()
{
    stopTimer();
}

void SpectrumView::timerCallback()
{
    // 入力と出力は、読める数が違うことがある（2 つを読む間に、音の処理が次のブロックを書く）ので、書く位置は別々に持つ
    // （同じ位置を使うと、少なく読めた側の輪に古い音が残り、つなぎ目の段差でスペクトルが一瞬にじむ）
    auto drain = [this] (SpectrumFifo& fifo, std::vector<float>& ring, int& pos)
    {
        const int n = fifo.pull (pullBuf.data(), static_cast<int> (pullBuf.size()));
        for (int i = 0; i < n; ++i)
            ring[static_cast<size_t> ((pos + i) % kFftSize)] = pullBuf[static_cast<size_t> (i)];
        pos = (pos + n) % kFftSize;
    };
    drain (proc.inputFifo, inRing, inRingPos);
    drain (proc.outputFifo, outRing, outRingPos);

    computeSpectrum (inRing, inRingPos, inPow, inDb);
    computeSpectrum (outRing, outRingPos, outPow, outDb);
    updateWarp();

    // 一律のときは有声F4以降と無声F4以降を使わないので、灰色にする
    const bool aboveOn = settings.warpMode != vcab::shift::WarpMode::uniform;
    for (size_t k = 1; k < 3; ++k)
    {
        modeLabel[k].setAlpha (aboveOn ? 1.0f : 0.45f);
        modeCombo[k].setEnabled (aboveOn);
        modeCombo[k].setAlpha (aboveOn ? 1.0f : 0.45f);
    }
    repaint();
}

void SpectrumView::computeSpectrum (const std::vector<float>& ring, int ringPos, std::vector<float>& power, std::vector<float>& db)
{
    for (int i = 0; i < kFftSize; ++i)
        work[static_cast<size_t> (i)] = ring[static_cast<size_t> ((ringPos + i) % kFftSize)] * window[static_cast<size_t> (i)];
    fft.transform (work.data(), kFftSize, false);
    // パワーのままならし、描く値（dB）はそこから求める
    for (int b = 0; b <= kFftSize / 2; ++b)
    {
        auto& p = power[static_cast<size_t> (b)];
        p = kSmooth * p + (1.0f - kSmooth) * std::norm (work[static_cast<size_t> (b)]);
        db[static_cast<size_t> (b)] = juce::jlimit (kMinDb - 20.0f, kMaxDb + 20.0f, 10.0f * std::log10 (p + 1.0e-14f));
    }
}

void SpectrumView::updateWarp()
{
    settings = proc.currentSettings();
    std::array<float, 4> anchors = settings.anchor, formants {};
    const auto& st = proc.status();
    for (int k = 0; k < 4; ++k)
    {
        tracked[static_cast<size_t> (k)] = st.tracked[static_cast<size_t> (k)].load();
        formants[static_cast<size_t> (k)] = st.formant[static_cast<size_t> (k)].load();
    }
    if (settings.warpMode == vcab::shift::WarpMode::formants)
        anchors = formants;
    warp.build (settings.formant, settings.delta, anchors, settings.aboveF4);
    warpU.build (settings.unvoicedFormant, settings.unvoicedDelta, anchors, settings.unvoicedAboveF4);
    // EQ の位置（音の処理と同じ求め方）
    const auto eqA = vcab::shift::eqAnchors (settings, formants);
    eqCentreV = vcab::shift::eqFormantCentres (settings, eqA, 0);
    eqCentreU = vcab::shift::eqFormantCentres (settings, eqA, 1);
    const float f0 = st.f0.load();
    voicedNow = f0 > 0.0f;
    if (voicedNow)
        lastF0 = f0;
}

float SpectrumView::pointHz (int i) const
{
    if (! eqView())
        return warp.anchorPositions()[static_cast<size_t> (i % 4)];
    // EQ: 音の処理が実際に使う中心（標本化周波数の 0.45 倍までに収めたもの）
    const double fs = proc.sampleRate() > 0.0 ? proc.sampleRate() : 48000.0;
    if (i == 0)
        return vcab::shift::eqClampHz ((lastF0 > 0.0f ? lastF0 : 120.0f) * std::exp2 (settings.pitch / 12.0f), fs); // まだ声が来ていなければ、仮に 120Hz の声
    return vcab::shift::eqClampHz (i <= 4 ? eqCentreV[static_cast<size_t> (i - 1)] : eqCentreU[static_cast<size_t> (i - 5)], fs);
}

vcab::shift::P SpectrumView::pointParam (int i) const
{
    const auto offset = [] (vcab::shift::P first, int k) { return static_cast<vcab::shift::P> (static_cast<int> (first) + k); };
    if (eqView())
        return i <= 4 ? offset (vcab::shift::P::eqF0, i) : offset (vcab::shift::P::eqUf1, i - 5);
    return i < 4 ? offset (vcab::shift::P::f1Delta, i) : offset (vcab::shift::P::uf1Delta, i - 4);
}

float SpectrumView::pointValue (int i) const
{
    if (eqView())
        return i <= 4 ? settings.eq[static_cast<size_t> (i)] : settings.unvoicedEq[static_cast<size_t> (i - 5)];
    return i < 4 ? settings.delta[static_cast<size_t> (i)] : settings.unvoicedDelta[static_cast<size_t> (i - 4)];
}

juce::Rectangle<float> SpectrumView::plotArea() const
{
    return getLocalBounds().toFloat().withTrimmedLeft (46.0f).withTrimmedRight (52.0f).withTrimmedTop (30.0f).withTrimmedBottom (26.0f);
}

float SpectrumView::maxHz() const
{
    const double fs = proc.sampleRate();
    return static_cast<float> (std::min (20000.0, fs > 0.0 ? fs * 0.5 : 24000.0));
}

float SpectrumView::xForHz (float hz) const
{
    const auto a = plotArea();
    const float t = std::log (hz / kMinHz) / std::log (maxHz() / kMinHz);
    return a.getX() + t * a.getWidth();
}

float SpectrumView::hzForX (float x) const
{
    const auto a = plotArea();
    const float t = (x - a.getX()) / a.getWidth();
    return kMinHz * std::pow (maxHz() / kMinHz, t);
}

float SpectrumView::yForDb (float db) const
{
    const auto a = plotArea();
    return a.getY() + (kMaxDb - db) / (kMaxDb - kMinDb) * a.getHeight();
}

float SpectrumView::yForShift (float st) const
{
    const auto a = plotArea();
    return a.getCentreY() - st / kShiftRange * a.getHeight() * 0.5f;
}

float SpectrumView::shiftForY (float y) const
{
    const auto a = plotArea();
    return (a.getCentreY() - y) / (a.getHeight() * 0.5f) * kShiftRange;
}

bool SpectrumView::pointsVisible() const
{
    // EQ の点は、動かし方によらず出す（一律でも、追いかけた F1〜F4 に追従する）
    return eqView() || settings.warpMode != vcab::shift::WarpMode::uniform;
}

juce::Point<float> SpectrumView::pointPos (int i) const
{
    // 縦は、フォルマントでは有声・無声とも、フォルマントのつまみからの差（無声は無声フォルマントとの違いの分だけずれる）。EQ では量（dB）。
    // 目盛りの外は端に置く（縦も横も。EQ の位置は動かした後なので、つまみを大きくすると、グラフの周波数の範囲の外へ出ることがある）
    const auto a = plotArea();
    return { juce::jlimit (a.getX(), a.getRight(), xForHz (pointHz (i)) + (unvoicedPoint (i) ? kUnvoicedOffset : 0.0f)),
             yForShift (juce::jlimit (-kShiftRange, kShiftRange, pointOffset (i) + pointValue (i))) };
}

int SpectrumView::hitPoint (juce::Point<float> p) const
{
    if (! pointsVisible())
        return -1;
    int best = -1;
    float bestD = kHitRadius;
    for (int i = 0; i < numPoints(); ++i)
    {
        const float d = pointPos (i).getDistanceFrom (p);
        if (d <= bestD)
        {
            bestD = d;
            best = i;
        }
    }
    return best;
}

void SpectrumView::paint (juce::Graphics& g)
{
    if (curveView())
    {
        paintCurves (g);
        return;
    }
    g.fillAll (kGraph);
    const auto a = plotArea();
    g.setFont (juce::FontOptions (kFont - 3.0f));

    // 目盛り: 周波数
    const float freqs[] = { 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000 };
    for (float f : freqs)
    {
        if (f > maxHz())
            continue;
        const float x = xForHz (f);
        g.setColour (kGrid);
        g.drawVerticalLine (juce::roundToInt (x), a.getY(), a.getBottom());
        g.setColour (kDim);
        const auto label = f >= 1000.0f ? juce::String (f / 1000.0f, 0) + "k" : juce::String (f, 0);
        g.drawText (label, juce::Rectangle<float> (x - 30.0f, a.getBottom() + 3.0f, 60.0f, 18.0f), juce::Justification::centred);
    }
    // 目盛り: 左 dB
    for (float db = kMinDb; db <= kMaxDb; db += 24.0f)
    {
        const float y = yForDb (db);
        g.setColour (kGrid);
        g.drawHorizontalLine (juce::roundToInt (y), a.getX(), a.getRight());
        g.setColour (kDim);
        g.drawText (juce::String (db, 0), juce::Rectangle<float> (0.0f, y - 9.0f, a.getX() - 6.0f, 18.0f), juce::Justification::centredRight);
    }
    // 目盛り: 右 半音
    for (float st = -kShiftRange; st <= kShiftRange; st += 3.0f)
    {
        const float y = yForShift (st);
        g.setColour (kWarpColour.withAlpha (st == 0.0f ? 0.35f : 0.12f));
        g.drawHorizontalLine (juce::roundToInt (y), a.getX(), a.getRight());
        g.setColour (kWarpColour.withAlpha (0.8f));
        g.drawText ((st > 0 ? "+" : "") + juce::String (st, 0), juce::Rectangle<float> (a.getRight() + 6.0f, y - 9.0f, 46.0f, 18.0f),
                    juce::Justification::centredLeft);
    }
    g.setColour (kDim);
    g.drawText ("dB", juce::Rectangle<float> (0.0f, 4.0f, a.getX() - 6.0f, 20.0f), juce::Justification::centredRight);
    g.setColour (kWarpColour.withAlpha (0.8f));
    g.drawText (eqView() ? juce::String ("dB") : utf8 ("差"), juce::Rectangle<float> (a.getRight() + 6.0f, 4.0f, 46.0f, 20.0f), juce::Justification::centredLeft);

    // 凡例
    {
        float x = a.getX() + 4.0f;
        auto legend = [&] (juce::Colour c, const char* text)
        {
            g.setColour (c);
            g.fillRect (x, 13.0f, 16.0f, 3.0f);
            g.setColour (kText);
            const auto s = utf8 (text);
            const float w = juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), s) + 4.0f;
            g.drawText (s, juce::Rectangle<float> (x + 20.0f, 4.0f, w, 20.0f), juce::Justification::centredLeft);
            x += 26.0f + w;
        };
        legend (kInputColour, "入力");
        legend (kOutputColour, "出力");
        if (eqView())
        {
            legend (kWarpColour, "有声の EQ");
            legend (kUnvoicedWarpColour, "無声の EQ");
        }
        else
        {
            legend (kWarpColour, "有声の動く量（有声フォルマントからの差）");
            legend (kUnvoicedWarpColour, "無声の動く量");
        }
    }

    // 声の高さと遅延（グラフの中の右上）
    {
        const float f0 = proc.status().f0.load();
        const double fs = proc.sampleRate();
        juce::String text = utf8 ("声の高さ ");
        if (f0 > 0.0f)
            text << juce::roundToInt (f0) << utf8 (" → ") << juce::roundToInt (f0 * std::exp2 (settings.pitch / 12.0f)) << " Hz";
        else
            text << utf8 ("（無声）");
        if (fs > 0.0)
            text << utf8 ("　遅延 ") << juce::String (proc.latency() * 1000.0 / fs, 1) << " ms";
        const float w = juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), text) + 12.0f;
        const auto box = juce::Rectangle<float> (a.getRight() - w - 4.0f, a.getY() + 4.0f, w, 20.0f);
        g.setColour (kGraph.withAlpha (0.8f));
        g.fillRect (box);
        g.setColour (kText);
        g.drawText (text, box, juce::Justification::centred);
    }

    g.saveState();
    g.reduceClipRegion (a.toNearestInt());

    // 声の高さを探す範囲（探索下限〜上限。上限は下限の 1.5 倍より狭くしない、処理と同じ値）を薄く塗る
    {
        const float x0 = xForHz (settings.pitchMin), x1 = xForHz (settings.pitchMax);
        g.setColour (kInputColour.withAlpha (0.08f));
        g.fillRect (juce::Rectangle<float> (x0, a.getY(), x1 - x0, a.getHeight()));
        g.setColour (kInputColour.withAlpha (0.3f));
        g.drawVerticalLine (juce::roundToInt (x0), a.getY(), a.getBottom());
        g.drawVerticalLine (juce::roundToInt (x1), a.getY(), a.getBottom());
    }

    // スペクトル
    const double fs = proc.sampleRate() > 0.0 ? proc.sampleRate() : 48000.0;
    auto spectrumPath = [&] (const std::vector<float>& db)
    {
        juce::Path path;
        bool started = false;
        for (float x = a.getX(); x <= a.getRight(); x += 1.0f)
        {
            // 画素の幅の中の一番大きい区画（低い側は補間）
            const float f0 = hzForX (x), f1 = hzForX (x + 1.0f);
            const float b0 = static_cast<float> (f0 * kFftSize / fs), b1 = static_cast<float> (f1 * kFftSize / fs);
            float v;
            if (b1 - b0 < 1.0f)
            {
                const int i = juce::jlimit (0, kFftSize / 2 - 1, static_cast<int> (b0));
                const float t = b0 - static_cast<float> (i);
                v = db[static_cast<size_t> (i)] + t * (db[static_cast<size_t> (i + 1)] - db[static_cast<size_t> (i)]);
            }
            else
            {
                v = kMinDb - 20.0f;
                for (int i = static_cast<int> (b0); i <= std::min (static_cast<int> (b1), kFftSize / 2); ++i)
                    v = std::max (v, db[static_cast<size_t> (i)]);
            }
            const float y = yForDb (v);
            if (! started)
            {
                path.startNewSubPath (x, y);
                started = true;
            }
            else
                path.lineTo (x, y);
        }
        return path;
    };
    // 声の高さ（入力: 青、ピッチを変えた後: 橙の点線）
    const float f0 = proc.status().f0.load();
    if (f0 > 0.0f)
    {
        const float dash[] = { 4.0f, 4.0f };
        const float outF0 = f0 * std::exp2 (settings.pitch / 12.0f);
        for (auto [hz, colour] : { std::pair<float, juce::Colour> { f0, kInputColour }, { outF0, kOutputColour } })
        {
            if (hz < kMinHz || hz > maxHz())
                continue;
            const float x = xForHz (hz);
            juce::Path line;
            line.startNewSubPath (x, a.getY());
            line.lineTo (x, a.getBottom());
            juce::Path dashed;
            juce::PathStrokeType (1.2f).createDashedStroke (dashed, line, dash, 2);
            g.setColour (colour.withAlpha (0.7f));
            g.fillPath (dashed);
        }
    }

    g.setColour (kInputColour.withAlpha (0.85f));
    g.strokePath (spectrumPath (inDb), juce::PathStrokeType (1.3f));
    g.setColour (kOutputColour.withAlpha (0.9f));
    g.strokePath (spectrumPath (outDb), juce::PathStrokeType (1.3f));

    // 動く量の線（無声を先に描き、有声を手前に）
    auto warpPath = [&] (const vcab::shift::WarpMap& w, float knob)
    {
        juce::Path path;
        for (float x = a.getX(); x <= a.getRight(); x += 2.0f)
        {
            const float y = yForShift (juce::jlimit (-kShiftRange, kShiftRange, w.shiftAt (hzForX (x)) - knob));
            if (x == a.getX())
                path.startNewSubPath (x, y);
            else
                path.lineTo (x, y);
        }
        return path;
    };
    // EQ の線: ベル形（両端の点を下げるときは棚形）を足し合わせた大きさ
    auto eqPath = [&] (bool voiced)
    {
        juce::Path path;
        for (float x = a.getX(); x <= a.getRight(); x += 2.0f)
        {
            const float f = hzForX (x);
            float db = 0.0f;
            if (voiced)
            {
                db += vcab::shift::eqBandDb (f, pointHz (0), settings.eq[0], vcab::shift::kEqBandwidthF0, vcab::shift::kEqShelfVoiced[0], fs);
                for (int k = 0; k < 4; ++k)
                    db += vcab::shift::eqBandDb (f, eqCentreV[static_cast<size_t> (k)], settings.eq[static_cast<size_t> (k + 1)], vcab::shift::kEqBandwidthFormant,
                                         vcab::shift::kEqShelfVoiced[static_cast<size_t> (k + 1)], fs);
            }
            else
                for (int k = 0; k < 4; ++k)
                    db += vcab::shift::eqBandDb (f, eqCentreU[static_cast<size_t> (k)], settings.unvoicedEq[static_cast<size_t> (k)], vcab::shift::kEqBandwidthFormant,
                                         vcab::shift::kEqShelfUnvoiced[static_cast<size_t> (k)], fs);
            const float y = yForShift (juce::jlimit (-kShiftRange, kShiftRange, db));
            if (x == a.getX())
                path.startNewSubPath (x, y);
            else
                path.lineTo (x, y);
        }
        return path;
    };
    g.setColour (kUnvoicedWarpColour);
    // 無声も、フォルマントのつまみからの差で描く
    g.strokePath (eqView() ? eqPath (false) : warpPath (warpU, settings.formant), juce::PathStrokeType (1.8f));
    g.setColour (kWarpColour);
    g.strokePath (eqView() ? eqPath (true) : warpPath (warp, settings.formant), juce::PathStrokeType (2.2f));

    // 有声・無声の履歴（下端の帯。右端が今。スペクトルの線に隠れないよう、線より手前に描く）
    {
        constexpr int kFrames = 600; // 5ms ごとに 3 秒
        const auto strip = a.withTop (a.getBottom() - 5.0f);
        g.setColour (kUnvoicedColour);
        g.fillRect (strip);
        g.setColour (kInputColour);
        const auto& st = proc.status();
        const int64_t count = st.voicingCount.load();
        const float frameWidth = strip.getWidth() / kFrames;
        const int frames = static_cast<int> (std::min<int64_t> (kFrames, count));
        auto voicedAt = [&] (int i) { return st.voicing[static_cast<size_t> ((count - 1 - i) % vcab::shift::EngineStatus::kVoicingHistory)].load(); };
        // 続いている有声を 1 つの四角で描く（フレームごとに描くと、継ぎ目がまだらになる）
        for (int i = 0; i < frames; ++i)
        {
            if (! voicedAt (i))
                continue;
            int end = i + 1;
            while (end < frames && voicedAt (end))
                ++end;
            const float x0 = strip.getRight() - frameWidth * static_cast<float> (end);
            g.fillRect (juce::Rectangle<float> (x0, strip.getY(), frameWidth * static_cast<float> (end - i), strip.getHeight()));
            i = end;
        }
    }
    g.restoreState();

    // 点と数字（数字はほかの点と前の数字を避けて置き、点は数字より手前に描く）。
    // フォルマント: 0〜3 が有声の丸、4〜7 が無声のひし形。EQ: 0〜4 が有声の丸（基音、F1〜F4）、5〜8 が無声のひし形
    if (pointsVisible())
    {
        const int kPoints = numPoints();
        juce::Rectangle<float> circles[9], labels[9];
        for (int i = 0; i < kPoints; ++i)
        {
            const float r = (i == hoverPoint || i == dragPoint) ? kPointRadius + 2.0f : kPointRadius;
            circles[i] = juce::Rectangle<float> (r * 2.0f, r * 2.0f).withCentre (pointPos (i));
        }
        for (int i = 0; i < kPoints; ++i)
        {
            const auto p = pointPos (i);
            const float f = pointHz (i);
            const float d = pointValue (i);
            const auto sign = juce::String (d >= 0.0f ? "+" : "") + juce::String (d, 1);
            juce::String text;
            if (eqView())
            {
                const auto name = i == 0 ? juce::String ("F0") : "F" + juce::String (i);
                text = unvoicedPoint (i) ? utf8 ("無声") + " " + sign + "dB"
                                         : name + " " + juce::String (juce::roundToInt (f)) + "Hz " + sign + "dB";
            }
            else
            {
                const auto diff = utf8 ("差") + sign;
                text = i < 4 ? "F" + juce::String (i + 1) + " " + juce::String (juce::roundToInt (f)) + "Hz " + diff
                             : utf8 ("無声") + " " + diff;
            }
            const float w = juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), text) + 6.0f;
            // 点の上下（近い順）、次に左右へずらした所を試し、重ならない最初の所に置く。どこも重なるなら、重なりが一番小さい所
            const float offsets[] = { -30.0f, 12.0f, -52.0f, 34.0f, -74.0f, 56.0f, -96.0f, 78.0f };
            const float sides[] = { 0.0f, -(w * 0.5f + 10.0f), w * 0.5f + 10.0f };
            juce::Rectangle<float> box;
            float bestArea = -1.0f;
            for (float side : sides)
            {
                for (float off : offsets)
                {
                    const auto cand = juce::Rectangle<float> (p.x - w * 0.5f + side, p.y + off, w, 18.0f).constrainedWithin (a);
                    const auto overlap = [&cand] (juce::Rectangle<float> r)
                    {
                        const auto c = cand.getIntersection (r);
                        return c.getWidth() * c.getHeight();
                    };
                    float area = 0.0f;
                    for (int j = 0; j < kPoints; ++j)
                    {
                        area += overlap (circles[j].expanded (2.0f));
                        if (j < i)
                            area += overlap (labels[j]);
                    }
                    if (bestArea < 0.0f || area < bestArea)
                    {
                        bestArea = area;
                        box = cand;
                    }
                    if (area <= 0.0f)
                        break;
                }
                if (bestArea <= 0.0f)
                    break;
            }
            labels[i] = box;
            g.setColour (kGraph.withAlpha (0.7f));
            g.fillRect (box);
            g.setColour (unvoicedPoint (i) ? kUnvoicedWarpColour : kText);
            g.drawText (text, box, juce::Justification::centred);
        }
        // 塗りつぶすか（白抜きは、追いかけられていない所）。フォルマントは追従のときだけ、EQ は帯域固定でないとき。EQ の基音は、いま有声か
        auto filled = [&] (int i)
        {
            if (eqView())
                return i == 0 ? voicedNow : settings.warpMode == vcab::shift::WarpMode::bands || tracked[static_cast<size_t> ((unvoicedPoint (i) ? i - 5 : i - 1))];
            return settings.warpMode != vcab::shift::WarpMode::formants || tracked[static_cast<size_t> (i % 4)];
        };
        // 無声のひし形を先に、有声の丸を手前に
        for (int i = kPoints - 1; i >= 0; --i)
        {
            const auto colour = unvoicedPoint (i) ? kUnvoicedWarpColour : kWarpColour;
            juce::Path shape;
            if (! unvoicedPoint (i))
                shape.addEllipse (circles[i]);
            else
            {
                const auto c = circles[i];
                shape.startNewSubPath (c.getCentreX(), c.getY());
                shape.lineTo (c.getRight(), c.getCentreY());
                shape.lineTo (c.getCentreX(), c.getBottom());
                shape.lineTo (c.getX(), c.getCentreY());
                shape.closeSubPath();
            }
            if (filled (i))
            {
                g.setColour (colour);
                g.fillPath (shape);
            }
            else
            {
                g.setColour (kGraph);
                g.fillPath (shape);
                g.setColour (colour);
                g.strokePath (shape, juce::PathStrokeType (2.0f));
            }
        }
    }
}

void SpectrumView::setParam (vcab::shift::P id, float v)
{
    auto* p = proc.param (id);
    p->setValueNotifyingHost (p->convertTo0to1 (v));
}

void SpectrumView::begin (vcab::shift::P id) { proc.param (id)->beginChangeGesture(); }
void SpectrumView::end (vcab::shift::P id) { proc.param (id)->endChangeGesture(); }

void SpectrumView::mouseMove (const juce::MouseEvent& e)
{
    const int before = hoverPoint;
    if (curveView())
    {
        hoverPoint = hitCurvePoint (e.position);
        setMouseCursor (hoverPoint >= 0 ? juce::MouseCursor::UpDownLeftRightResizeCursor : juce::MouseCursor::NormalCursor);
        if (before != hoverPoint)
            repaint();
        return;
    }
    hoverPoint = hitPoint (e.position);
    setMouseCursor (hoverPoint >= 0 ? (movesSideways (hoverPoint) ? juce::MouseCursor::UpDownLeftRightResizeCursor
                                                                                  : juce::MouseCursor::UpDownResizeCursor)
                                    : juce::MouseCursor::NormalCursor);
    if (before != hoverPoint)
        repaint();
}

void SpectrumView::mouseExit (const juce::MouseEvent&)
{
    // グラフの外へ出たら、点の強調を戻す（戻さないと、最後に乗っていた点が大きいまま残る）
    if (hoverPoint >= 0)
    {
        hoverPoint = -1;
        repaint();
    }
}

void SpectrumView::mouseDown (const juce::MouseEvent& e)
{
    updateWarp();
    if (curveView())
    {
        if (e.mods.isPopupMenu())
        {
            drag = Drag::none;
            dragPoint = -1;
            // 右クリック: 点の上なら消し、何もないところなら足す
            const int c = hitCurvePoint (e.position);
            if (c >= 0)
                removeCurvePoint (c);
            else if (plotArea().contains (e.position))
                addCurvePointNear (e.position);
            hoverPoint = -1;
            updateWarp();
            repaint();
            return;
        }
        dragPoint = hitCurvePoint (e.position);
        drag = dragPoint >= 0 ? Drag::point : Drag::none;
        if (dragPoint >= 0)
        {
            begin (curveHzParam (dragPoint));
            begin (curveStParam (dragPoint));
        }
        return;
    }
    dragPoint = hitPoint (e.position);
    if (dragPoint >= 0)
    {
        drag = Drag::point;
        begin (pointParam (dragPoint));
        if (movesSideways (dragPoint))
            begin (freqId (dragPoint));
    }
    else
        drag = Drag::none;
}

void SpectrumView::mouseDrag (const juce::MouseEvent& e)
{
    if (drag == Drag::point && curveView())
    {
        const int i = dragPoint;
        const float off = i >= vcab::shift::kCurvePoints ? kUnvoicedOffset : 0.0f;
        setParam (curveStParam (i), juce::jlimit (-12.0f, 12.0f, std::round (shiftForY (e.position.y) * 10.0f) / 10.0f));
        setParam (curveHzParam (i), juce::jlimit (kCurveMinHz, kCurveMaxHz, std::round (curveHzForX (e.position.x - off))));
    }
    else if (drag == Drag::point)
    {
        const int i = dragPoint;
        const float delta = juce::jlimit (-12.0f, 12.0f, shiftForY (e.position.y) - pointOffset (i));
        setParam (pointParam (i), delta);
        if (movesSideways (i))
        {
            // 範囲と、隣の点との間隔（1.15 倍）の中に収める
            const auto& r = vcab::shift::kFormantRanges[static_cast<size_t> (i)];
            float lo = r.lo, hi = r.hi;
            if (i > 0)
                lo = std::max (lo, settings.anchor[static_cast<size_t> (i - 1)] * vcab::shift::kMinAnchorRatio);
            if (i < 3)
                hi = std::min (hi, settings.anchor[static_cast<size_t> (i + 1)] / vcab::shift::kMinAnchorRatio);
            if (lo <= hi)
                setParam (freqId (i), juce::jlimit (lo, hi, hzForX (e.position.x)));
        }
    }
    updateWarp();
    repaint();
}

void SpectrumView::mouseUp (const juce::MouseEvent&)
{
    if (drag == Drag::point && curveView())
    {
        end (curveHzParam (dragPoint));
        end (curveStParam (dragPoint));
    }
    else if (drag == Drag::point)
    {
        end (pointParam (dragPoint));
        if (movesSideways (dragPoint))
            end (freqId (dragPoint));
    }
    drag = Drag::none;
    dragPoint = -1;
    repaint();
}

void SpectrumView::mouseDoubleClick (const juce::MouseEvent& e)
{
    if (curveView())
    {
        const int c = hitCurvePoint (e.position);
        if (c >= 0)
        {
            begin (curveStParam (c));
            setParam (curveStParam (c), 0.0f);
            end (curveStParam (c));
        }
        updateWarp();
        repaint();
        return;
    }
    const int i = hitPoint (e.position);
    if (i < 0)
        return;
    begin (pointParam (i));
    setParam (pointParam (i), 0.0f);
    end (pointParam (i));
    if (movesSideways (i))
    {
        begin (freqId (i));
        setParam (freqId (i), vcab::shift::paramInfo (freqId (i)).defaultValue);
        end (freqId (i));
    }
    updateWarp();
    repaint();
}

void SpectrumView::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    const float step = (w.deltaY > 0.0f ? 0.5f : -0.5f);
    if (w.deltaY == 0.0f)
        return;
    if (curveView())
    {
        const int c = hitCurvePoint (e.position);
        if (c >= 0)
        {
            begin (curveStParam (c));
            setParam (curveStParam (c), juce::jlimit (-12.0f, 12.0f, curvePointSt (c) + step));
            end (curveStParam (c));
        }
        repaint();
        return;
    }
    const int i = hitPoint (e.position);
    if (i >= 0)
    {
        begin (pointParam (i));
        setParam (pointParam (i), juce::jlimit (-12.0f, 12.0f, pointValue (i) + step));
        end (pointParam (i));
    }
    updateWarp();
    repaint();
}

// ---- 「可変」のグラフ（高さに応じた可変。4.2） ----

float SpectrumView::xForCurveHz (float hz) const
{
    const auto a = plotArea();
    return a.getX() + std::log (hz / kCurveMinHz) / std::log (kCurveMaxHz / kCurveMinHz) * a.getWidth();
}

float SpectrumView::curveHzForX (float x) const
{
    const auto a = plotArea();
    return kCurveMinHz * std::pow (kCurveMaxHz / kCurveMinHz, (x - a.getX()) / a.getWidth());
}

vcab::shift::P SpectrumView::curveHzParam (int i)
{
    using vcab::shift::P;
    const int n = vcab::shift::kCurvePoints;
    return static_cast<P> (static_cast<int> (i < n ? P::vpHz1 : P::vfHz1) + i % n);
}

vcab::shift::P SpectrumView::curveStParam (int i)
{
    using vcab::shift::P;
    const int n = vcab::shift::kCurvePoints;
    return static_cast<P> (static_cast<int> (i < n ? P::vpSt1 : P::vfSt1) + i % n);
}

float SpectrumView::curvePointHz (int i) const
{
    const int n = vcab::shift::kCurvePoints;
    return (i < n ? settings.pitchCurve : settings.formantCurve).hz[static_cast<size_t> (i % n)];
}

float SpectrumView::curvePointSt (int i) const
{
    const int n = vcab::shift::kCurvePoints;
    return (i < n ? settings.pitchCurve : settings.formantCurve).st[static_cast<size_t> (i % n)];
}

bool SpectrumView::curvePointUsed (int i) const
{
    const int n = vcab::shift::kCurvePoints;
    return i % n < (i < n ? settings.pitchCurve : settings.formantCurve).n;
}

void SpectrumView::addCurvePoint (bool formant, juce::Point<float> at)
{
    using vcab::shift::P;
    const auto& c = formant ? settings.formantCurve : settings.pitchCurve;
    if (c.n >= vcab::shift::kCurvePoints)
        return;
    const int i = (formant ? vcab::shift::kCurvePoints : 0) + c.n;
    const float off = formant ? kUnvoicedOffset : 0.0f;
    const P count = formant ? P::vfCount : P::vpCount;
    for (P id : { curveHzParam (i), curveStParam (i), count })
        begin (id);
    setParam (curveHzParam (i), juce::jlimit (kCurveMinHz, kCurveMaxHz, std::round (curveHzForX (at.x - off))));
    setParam (curveStParam (i), juce::jlimit (-12.0f, 12.0f, std::round (shiftForY (at.y) * 10.0f) / 10.0f));
    setParam (count, static_cast<float> (c.n + 1));
    for (P id : { curveHzParam (i), curveStParam (i), count })
        end (id);
}

void SpectrumView::removeCurvePoint (int i)
{
    using vcab::shift::P;
    const int n = vcab::shift::kCurvePoints;
    const bool formant = i >= n;
    const auto c = formant ? settings.formantCurve : settings.pitchCurve;
    if (c.n <= vcab::shift::kCurveMinPoints)
        return;
    const int base = formant ? n : 0;
    // 後ろの点を 1 つずつ前へ詰め、空いた最後の枠は量を 0 に戻す
    for (int k = i - base; k < c.n; ++k)
    {
        const auto ks = static_cast<size_t> (k);
        const bool last = k == c.n - 1;
        begin (curveHzParam (base + k));
        begin (curveStParam (base + k));
        setParam (curveHzParam (base + k), last ? vcab::shift::kCurveDefaultHz[ks] : c.hz[ks + 1]);
        setParam (curveStParam (base + k), last ? 0.0f : c.st[ks + 1]);
        end (curveHzParam (base + k));
        end (curveStParam (base + k));
    }
    const P count = formant ? P::vfCount : P::vpCount;
    begin (count);
    setParam (count, static_cast<float> (c.n - 1));
    end (count);
}

void SpectrumView::addCurvePointNear (juce::Point<float> at)
{
    // 線が近いほうの曲線に足す（そちらが 4 つで埋まっていれば、もう片方に）
    const float hz = curveHzForX (at.x);
    const float dp = std::abs (yForShift (juce::jlimit (-kShiftRange, kShiftRange, settings.pitchCurve.at (hz))) - at.y);
    const float df = std::abs (yForShift (juce::jlimit (-kShiftRange, kShiftRange, settings.formantCurve.at (hz))) - at.y);
    bool formant = df < dp;
    if ((formant ? settings.formantCurve : settings.pitchCurve).n >= vcab::shift::kCurvePoints)
        formant = ! formant;
    addCurvePoint (formant, at);
}

juce::Point<float> SpectrumView::curvePointPos (int i) const
{
    const float off = i >= vcab::shift::kCurvePoints ? kUnvoicedOffset : 0.0f;
    return { xForCurveHz (curvePointHz (i)) + off, yForShift (juce::jlimit (-kShiftRange, kShiftRange, curvePointSt (i))) };
}

int SpectrumView::hitCurvePoint (juce::Point<float> p) const
{
    int best = -1;
    float bestD = kHitRadius;
    for (int i = 0; i < 2 * vcab::shift::kCurvePoints; ++i)
    {
        if (! curvePointUsed (i))
            continue;
        const float d = curvePointPos (i).getDistanceFrom (p);
        if (d <= bestD)
        {
            bestD = d;
            best = i;
        }
    }
    return best;
}

void SpectrumView::paintCurves (juce::Graphics& g)
{
    g.fillAll (kGraph);
    const auto a = plotArea();
    g.setFont (juce::FontOptions (kFont - 3.0f));
    const juce::Colour pitchColour = kOutputColour, formantColour = kWarpColour;

    // 目盛り: 入力の声の高さ
    for (float f : { 50.0f, 100.0f, 150.0f, 200.0f, 300.0f, 400.0f, 600.0f, 800.0f })
    {
        const float x = xForCurveHz (f);
        g.setColour (kGrid);
        g.drawVerticalLine (juce::roundToInt (x), a.getY(), a.getBottom());
        g.setColour (kDim);
        g.drawText (juce::String (f, 0), juce::Rectangle<float> (x - 30.0f, a.getBottom() + 3.0f, 60.0f, 18.0f), juce::Justification::centred);
    }
    // 目盛り: 半音（左右とも）
    for (float st = -kShiftRange; st <= kShiftRange; st += 3.0f)
    {
        const float y = yForShift (st);
        g.setColour (kText.withAlpha (st == 0.0f ? 0.35f : 0.1f));
        g.drawHorizontalLine (juce::roundToInt (y), a.getX(), a.getRight());
        g.setColour (kDim);
        const auto label = (st > 0 ? "+" : "") + juce::String (st, 0);
        g.drawText (label, juce::Rectangle<float> (0.0f, y - 9.0f, a.getX() - 6.0f, 18.0f), juce::Justification::centredRight);
        g.drawText (label, juce::Rectangle<float> (a.getRight() + 6.0f, y - 9.0f, 46.0f, 18.0f), juce::Justification::centredLeft);
    }
    g.setColour (kDim);
    g.drawText (utf8 ("半音"), juce::Rectangle<float> (0.0f, 4.0f, a.getX() - 6.0f, 20.0f), juce::Justification::centredRight);
    g.drawText ("Hz", juce::Rectangle<float> (a.getRight() + 6.0f, a.getBottom() + 3.0f, 46.0f, 18.0f), juce::Justification::centredLeft);

    // 凡例
    {
        float x = a.getX() + 4.0f;
        auto legend = [&] (juce::Colour c, const char* text)
        {
            g.setColour (c);
            g.fillRect (x, 13.0f, 16.0f, 3.0f);
            g.setColour (kText);
            const auto s = utf8 (text);
            const float w = juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), s) + 4.0f;
            g.drawText (s, juce::Rectangle<float> (x + 20.0f, 4.0f, w, 20.0f), juce::Justification::centredLeft);
            x += 26.0f + w;
        };
        legend (pitchColour, "ピッチに足す量");
        legend (formantColour, "有声フォルマントに足す量");
    }

    const auto& st = proc.status();
    const float f0 = st.f0.load();
    const float nowPitch = st.curvePitch.load(), nowFormant = st.curveFormant.load();
    // いまの値（グラフの中の右上）
    {
        auto sgn = [] (float v)
        {
            if (std::abs (v) < 0.05f)
                v = 0.0f; // -0.0 と出さない
            return (v >= 0.0f ? "+" : "") + juce::String (v, 1);
        };
        juce::String text = utf8 ("入力 ");
        text << (f0 > 0.0f ? juce::String (juce::roundToInt (f0)) + " Hz" : utf8 ("（無声）"));
        text << utf8 ("　ピッチ ") << sgn (nowPitch) << utf8 ("　フォルマント ") << sgn (nowFormant);
        const float w = juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), text) + 12.0f;
        const auto box = juce::Rectangle<float> (a.getRight() - w - 4.0f, a.getY() + 4.0f, w, 20.0f);
        g.setColour (kGraph.withAlpha (0.8f));
        g.fillRect (box);
        g.setColour (kText);
        g.drawText (text, box, juce::Justification::centred);
    }

    g.saveState();
    g.reduceClipRegion (a.toNearestInt());
    // 声の高さを探す範囲
    {
        const float x0 = xForCurveHz (settings.pitchMin), x1 = xForCurveHz (settings.pitchMax);
        g.setColour (kInputColour.withAlpha (0.08f));
        g.fillRect (juce::Rectangle<float> (x0, a.getY(), x1 - x0, a.getHeight()));
        g.setColour (kInputColour.withAlpha (0.3f));
        g.drawVerticalLine (juce::roundToInt (x0), a.getY(), a.getBottom());
        g.drawVerticalLine (juce::roundToInt (x1), a.getY(), a.getBottom());
    }
    // 曲線（フォルマントを先に、ピッチを手前に）
    auto curvePath = [&] (const vcab::shift::Curve& c)
    {
        juce::Path path;
        for (float x = a.getX(); x <= a.getRight(); x += 2.0f)
        {
            const float y = yForShift (juce::jlimit (-kShiftRange, kShiftRange, c.at (curveHzForX (x))));
            if (x == a.getX())
                path.startNewSubPath (x, y);
            else
                path.lineTo (x, y);
        }
        return path;
    };
    g.setColour (formantColour);
    g.strokePath (curvePath (settings.formantCurve), juce::PathStrokeType (1.8f));
    g.setColour (pitchColour);
    g.strokePath (curvePath (settings.pitchCurve), juce::PathStrokeType (2.2f));
    // いまの入力の高さ（青の点線）と、いま足している量（白い輪）
    if (f0 > 0.0f)
    {
        const float x = xForCurveHz (juce::jlimit (kCurveMinHz, kCurveMaxHz, f0));
        juce::Path line;
        line.startNewSubPath (x, a.getY());
        line.lineTo (x, a.getBottom());
        juce::Path dashed;
        const float dash[] = { 4.0f, 4.0f };
        juce::PathStrokeType (1.2f).createDashedStroke (dashed, line, dash, 2);
        g.setColour (kInputColour.withAlpha (0.7f));
        g.fillPath (dashed);
        g.setColour (kText);
        for (float v : { nowPitch, nowFormant })
            g.drawEllipse (juce::Rectangle<float> (9.0f, 9.0f).withCentre ({ x, yForShift (juce::jlimit (-kShiftRange, kShiftRange, v)) }), 1.6f);
    }
    g.restoreState();

    // 点（フォルマントのひし形を先に、ピッチの丸を手前に）。乗っている点には値を出す
    const int n = vcab::shift::kCurvePoints;
    for (int i = 2 * n - 1; i >= 0; --i)
    {
        if (! curvePointUsed (i))
            continue;
        const bool formant = i >= n;
        const float r = (i == hoverPoint || i == dragPoint) ? kPointRadius + 2.0f : kPointRadius;
        const auto c = juce::Rectangle<float> (r * 2.0f, r * 2.0f).withCentre (curvePointPos (i));
        juce::Path shape;
        if (! formant)
            shape.addEllipse (c);
        else
        {
            shape.startNewSubPath (c.getCentreX(), c.getY());
            shape.lineTo (c.getRight(), c.getCentreY());
            shape.lineTo (c.getCentreX(), c.getBottom());
            shape.lineTo (c.getX(), c.getCentreY());
            shape.closeSubPath();
        }
        g.setColour (formant ? formantColour : pitchColour);
        g.fillPath (shape);
    }
    const int shown = dragPoint >= 0 ? dragPoint : hoverPoint;
    if (shown >= 0 && shown < 2 * n)
    {
        const float v = curvePointSt (shown);
        const auto text = (shown >= n ? utf8 ("フォルマント ") : utf8 ("ピッチ ")) + juce::String (juce::roundToInt (curvePointHz (shown))) + "Hz "
                          + (v >= 0.0f ? "+" : "") + juce::String (v, 1);
        const float w = juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), text) + 8.0f;
        const auto p = curvePointPos (shown);
        auto box = juce::Rectangle<float> (p.x - w * 0.5f, p.y - 32.0f, w, 18.0f);
        if (box.getY() < a.getY())
            box.setY (p.y + 14.0f);
        box = box.constrainedWithin (a);
        g.setColour (kGraph.withAlpha (0.85f));
        g.fillRect (box);
        g.setColour (kText);
        g.drawText (text, box, juce::Justification::centred);
    }
}
