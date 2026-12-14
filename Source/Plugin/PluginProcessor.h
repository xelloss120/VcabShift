#pragma once

#include "Engine.h"

#include <juce_audio_processors/juce_audio_processors.h>

#include <array>
#include <atomic>
#include <functional>

// 画面のスペクトル用に、音の処理のスレッドから音を渡す輪（書き手 1、読み手 1。ロックしない）
class SpectrumFifo
{
public:
    static constexpr int kSize = 1 << 15;

    void push (const float* x, int n)
    {
        int s1, n1, s2, n2;
        fifo.prepareToWrite (n, s1, n1, s2, n2);
        std::copy (x, x + n1, buffer.begin() + s1);
        std::copy (x + n1, x + n1 + n2, buffer.begin() + s2);
        fifo.finishedWrite (n1 + n2);
    }

    // 読めるだけ読む。返り値は読んだ数
    int pull (float* dst, int maxN)
    {
        int s1, n1, s2, n2;
        fifo.prepareToRead (maxN, s1, n1, s2, n2);
        std::copy (buffer.begin() + s1, buffer.begin() + s1 + n1, dst);
        std::copy (buffer.begin() + s2, buffer.begin() + s2 + n2, dst + n1);
        fifo.finishedRead (n1 + n2);
        return n1 + n2;
    }

private:
    juce::AbstractFifo fifo { kSize };
    std::array<float, kSize> buffer {};
};

class VcabShiftProcessor : public juce::AudioProcessor,
                           private juce::Timer
{
public:
    VcabShiftProcessor();
    ~VcabShiftProcessor() override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    // ホストのバイパス: 入力を、報告している遅延の分だけ遅らせて出す（遅らせないと、ホストの遅延の補正の分だけ早く出る）
    void processBlockBypassed (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    // 入力が止まった後も、最後の断片と追従 EQ（IIR）の余韻が少し残る（遅延の分は別に報告している）
    double getTailLengthSeconds() const override { return 0.1; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    juce::AudioProcessorValueTreeState& state() { return apvts; }
    juce::RangedAudioParameter* param (vcab::shift::P id) const { return params[static_cast<size_t> (id)]; }
    float value (vcab::shift::P id) const { return params[static_cast<size_t> (id)]->convertFrom0to1 (params[static_cast<size_t> (id)]->getValue()); }
    vcab::shift::Settings currentSettings() const;

    const vcab::shift::EngineStatus& status() const { return engine.status(); }
    double sampleRate() const { return engine.sampleRate(); }
    int latency() const { return getLatencySamples(); }

    SpectrumFifo inputFifo, outputFifo;

    // EXE 版だけ、外枠が入れる。音声の設定画面を開く（VST3 では空のまま）
    std::function<void()> openAudioSettings;

    // グラフの表示（false: 追従、true: EQ）。画面を閉じて開き直しても保つ（保存はしない）
    bool eqView = false;
    // グラフを「可変」（高さに応じた可変の曲線。4.2）にしているか。true のときは eqView より優先する
    bool curveView = false;

private:
    juce::AudioProcessorValueTreeState apvts;
    std::array<juce::RangedAudioParameter*, vcab::shift::kNumParams> params {};
    vcab::shift::Engine engine;
    std::vector<float> monoOut, delayedIn;

    // バイパス用に、入力をチャンネルごとに溜める輪（バイパスしていない間も溜めて、切り替えた直後から遅らせた音を出せるようにする）
    std::array<std::vector<float>, 2> dryRing;
    int64_t dryPos = 0, dryMask = 0;
    // 処理の今の遅延。ホストへの報告（setLatencySamples）は、画面のスレッドのタイマーで行う
    std::atomic<int> engineLatency { 0 };

    void run (juce::AudioBuffer<float>&, bool bypassed);
    void timerCallback() override;

    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout();

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (VcabShiftProcessor)
};
