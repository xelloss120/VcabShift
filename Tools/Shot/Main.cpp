// 開発用の画面の撮影ツール。WAV を実際の時間の速さで流しながら、プラグインの画面を PNG に書き出す。
//   vcabsh_shot 入力.wav 出力.png [キー=値 ...] [--at 秒]
// --at: 何秒流したところで撮るか（初期値 2 秒）
// --tooltip x,y: 画面の中の (x, y) にマウスを乗せたときのツールチップも描き込む（出る位置の確かめ用）
// --scale n: n 倍の解像度で描く（紹介画像用。初期値 1）
// --eq: グラフを EQ の表示にして撮る
// --curve: グラフを「可変」（高さに応じた可変の曲線。4.2）の表示にして撮る
//
// 紹介動画用（出力.png の代わりに --frames を付けると、出力.png の所はフォルダとして扱う）:
//   vcabsh_shot 入力.wav 出力フォルダ --frames [キー=値 ...] [--event 秒:キー=値 ...] [--click 秒:ボタンの文字 ...] [--scale n]
// 出力フォルダ: 00000.png …（1/30 秒ごと、音の終わりまで）、out.wav（出力の音）、
//              points.csv（コマごとの声の高さ、F1〜F4、追いかけているか、遅延）、layout.txt（部品の位置）
#include "PluginProcessor.h"
#include "SpectrumView.h"

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <algorithm>
#include <cstdio>
#include <vector>

namespace
{
struct Event
{
    int sample;
    std::string key;   // パラメータのキー。click のときはボタンの文字
    float value;
    bool click;
};

bool applySetting (VcabShiftProcessor& processor, const std::string& key, float value)
{
    for (const auto& p : vcab::shift::paramTable())
        if (key == p.key)
        {
            auto* param = processor.param (p.id);
            param->setValueNotifyingHost (param->convertTo0to1 (value));
            return true;
        }
    std::printf ("unknown parameter: %s\n", key.c_str());
    return false;
}

juce::Button* findButton (juce::Component& parent, const juce::String& text)
{
    for (auto* c : parent.getChildren())
    {
        if (auto* b = dynamic_cast<juce::Button*> (c); b != nullptr && b->getButtonText() == text)
            return b;
        if (auto* found = findButton (*c, text))
            return found;
    }
    return nullptr;
}

void writeLayout (juce::Component& parent, juce::Point<int> origin, std::FILE* f)
{
    for (auto* c : parent.getChildren())
    {
        if (! c->isVisible())
            continue;
        const auto b = c->getBounds() + origin;
        juce::String kind, text;
        if (dynamic_cast<SpectrumView*> (c) != nullptr)
            kind = "spectrum";
        else if (auto* combo = dynamic_cast<juce::ComboBox*> (c))
        {
            kind = "combo";
            text = combo->getText();
        }
        else if (auto* slider = dynamic_cast<juce::Slider*> (c))
        {
            kind = "slider";
            text = slider->getName();
        }
        else if (auto* label = dynamic_cast<juce::Label*> (c))
        {
            kind = "label";
            text = label->getText();
        }
        else if (auto* button = dynamic_cast<juce::Button*> (c))
        {
            kind = "button";
            text = button->getButtonText();
        }
        if (kind.isNotEmpty())
            std::fprintf (f, "%s\t%d\t%d\t%d\t%d\t%s\n", kind.toRawUTF8(), b.getX(), b.getY(), b.getWidth(), b.getHeight(), text.toRawUTF8());
        writeLayout (*c, b.getPosition(), f);
    }
}

int runFrames (VcabShiftProcessor& processor, const juce::AudioBuffer<float>& input, double fs, std::vector<Event> events,
               const juce::File& outDir, float scale)
{
    const int len = input.getNumSamples();
    std::stable_sort (events.begin(), events.end(), [] (const Event& x, const Event& y) { return x.sample < y.sample; });
    outDir.createDirectory();

    constexpr int kBlock = 256;
    processor.setPlayConfigDetails (2, 2, fs, kBlock);
    processor.prepareToPlay (fs, kBlock);
    std::unique_ptr<juce::AudioProcessorEditor> editor (processor.createEditor());
    editor->setVisible (true);

    auto open = [&] (const char* name)
    {
        std::FILE* f = nullptr;
        _wfopen_s (&f, outDir.getChildFile (name).getFullPathName().toWideCharPointer(), L"wb");
        return f;
    };
    {
        std::FILE* f = open ("layout.txt");
        std::fprintf (f, "editor\t0\t0\t%d\t%d\t\n", editor->getWidth(), editor->getHeight());
        writeLayout (*editor, {}, f);
        std::fclose (f);
    }
    std::FILE* points = open ("points.csv");
    std::fprintf (points, "frame,f0,f1,f2,f3,f4,t1,t2,t3,t4,latency_ms\n");

    auto* mm = juce::MessageManager::getInstance();
    const int perFrame = static_cast<int> (fs / 30.0);
    juce::AudioBuffer<float> block (2, kBlock), output (1, len);
    juce::MidiBuffer midi;
    juce::PNGImageFormat png;
    size_t nextEvent = 0;
    int sinceFrame = 0, frameIndex = 0;
    for (int pos = 0; pos + kBlock <= len; pos += kBlock)
    {
        for (; nextEvent < events.size() && events[nextEvent].sample <= pos; ++nextEvent)
        {
            const auto& e = events[nextEvent];
            if (e.click)
            {
                auto* b = findButton (*editor, juce::String (juce::CharPointer_UTF8 (e.key.c_str())));
                if (b == nullptr)
                {
                    std::printf ("no button: %s\n", e.key.c_str());
                    return 1;
                }
                b->triggerClick();
            }
            else if (! applySetting (processor, e.key, e.value))
                return 1;
        }
        for (int c = 0; c < 2; ++c)
            block.copyFrom (c, 0, input, std::min (c, input.getNumChannels() - 1), pos, kBlock);
        processor.processBlock (block, midi);
        output.copyFrom (0, pos, block, 0, 0, kBlock);
        if ((sinceFrame += kBlock) >= perFrame)
        {
            sinceFrame -= perFrame;
            mm->runDispatchLoopUntil (34); // 画面のタイマーを回す
            const auto image = editor->createComponentSnapshot (editor->getLocalBounds(), true, scale);
            const auto frameFile = outDir.getChildFile (juce::String (frameIndex).paddedLeft ('0', 5) + ".png");
            frameFile.deleteFile();
            juce::FileOutputStream out (frameFile);
            if (! out.openedOk() || ! png.writeImageToStream (image, out))
            {
                std::printf ("cannot write frame %d\n", frameIndex);
                return 1;
            }
            const auto& st = processor.status();
            std::fprintf (points, "%d,%.1f", frameIndex, st.f0.load());
            for (size_t k = 0; k < 4; ++k)
                std::fprintf (points, ",%.1f", st.formant[k].load());
            for (size_t k = 0; k < 4; ++k)
                std::fprintf (points, ",%d", st.tracked[k].load() ? 1 : 0);
            std::fprintf (points, ",%.2f\n", processor.latency() * 1000.0 / fs);
            ++frameIndex;
        }
    }
    std::fclose (points);

    const auto outWav = outDir.getChildFile ("out.wav");
    outWav.deleteFile();
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::OutputStream> stream (outWav.createOutputStream());
    auto options = juce::AudioFormatWriterOptions().withSampleRate (fs).withNumChannels (1).withBitsPerSample (32)
                       .withSampleFormat (juce::AudioFormatWriterOptions::SampleFormat::floatingPoint);
    std::unique_ptr<juce::AudioFormatWriter> writer (wav.createWriterFor (stream, options));
    if (writer == nullptr || ! writer->writeFromAudioSampleBuffer (output, 0, output.getNumSamples()))
    {
        std::printf ("cannot write out.wav\n");
        return 1;
    }
    writer.reset();
    std::printf ("%d frames\n", frameIndex);
    editor = nullptr;
    return 0;
}
} // namespace

static int run (int argc, char** argv)
{
    if (argc < 3)
    {
        std::printf ("usage: vcabsh_shot in.wav out.png [key=value ...] [--at seconds]\n"
                     "       vcabsh_shot in.wav outdir --frames [key=value ...] [--event sec:key=value] [--click sec:button]\n");
        return 1;
    }
    juce::ScopedJuceInitialiser_GUI gui;

    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    const juce::File inFile { juce::String (juce::CharPointer_UTF8 (argv[1])) };
    std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (inFile));
    if (reader == nullptr)
    {
        std::printf ("cannot read %s\n", argv[1]);
        return 1;
    }
    const double fs = reader->sampleRate;
    const int len = static_cast<int> (reader->lengthInSamples);
    juce::AudioBuffer<float> input (static_cast<int> (reader->numChannels), len);
    reader->read (&input, 0, len, 0, true, true);

    double at = 2.0;
    float scale = 1.0f;
    bool frames = false;
    std::vector<Event> events;
    juce::Point<int> tipAt { -1, -1 };
    auto processor = std::make_unique<VcabShiftProcessor>();
    for (int i = 3; i < argc; ++i)
    {
        const std::string a = argv[i];
        if (a == "--tooltip" && i + 1 < argc)
        {
            const auto xy = juce::StringArray::fromTokens (argv[++i], ",", "");
            tipAt = { xy[0].getIntValue(), xy[1].getIntValue() };
            continue;
        }
        if (a == "--eq")
        {
            processor->eqView = true;
            continue;
        }
        if (a == "--curve")
        {
            processor->curveView = true;
            continue;
        }
        if (a == "--frames")
        {
            frames = true;
            continue;
        }
        if (a == "--scale" && i + 1 < argc)
        {
            scale = std::stof (argv[++i]);
            continue;
        }
        if (a == "--at" && i + 1 < argc)
        {
            at = std::stod (argv[++i]);
            continue;
        }
        if ((a == "--event" || a == "--click") && i + 1 < argc)
        {
            const std::string s = argv[++i];
            const auto colon = s.find (':');
            const int sample = static_cast<int> (std::stod (s.substr (0, colon)) * fs);
            if (a == "--click")
                events.push_back ({ sample, s.substr (colon + 1), 0.0f, true });
            else
            {
                const auto eq = s.find ('=');
                events.push_back ({ sample, s.substr (colon + 1, eq - colon - 1), std::stof (s.substr (eq + 1)), false });
            }
            continue;
        }
        const auto eq = a.find ('=');
        if (eq == std::string::npos || ! applySetting (*processor, a.substr (0, eq), std::stof (a.substr (eq + 1))))
        {
            std::printf ("unknown argument: %s\n", a.c_str());
            return 1;
        }
    }

    if (frames)
        return runFrames (*processor, input, fs, events, juce::File (juce::String (juce::CharPointer_UTF8 (argv[2]))), scale);

    constexpr int kBlock = 256;
    processor->setPlayConfigDetails (2, 2, fs, kBlock);
    processor->prepareToPlay (fs, kBlock);
    std::unique_ptr<juce::AudioProcessorEditor> editor (processor->createEditor());
    editor->setVisible (true);

    juce::AudioBuffer<float> block (2, kBlock);
    juce::MidiBuffer midi;
    int pos = 0;
    const int total = static_cast<int> (at * fs);
    const int perTick = static_cast<int> (fs / 60.0);
    while (pos < total)
    {
        for (int done = 0; done < perTick; done += kBlock)
        {
            for (int c = 0; c < 2; ++c)
                for (int i = 0; i < kBlock; ++i)
                {
                    const int s = (pos + i) % len;
                    block.setSample (c, i, input.getSample (std::min (c, input.getNumChannels() - 1), s));
                }
            processor->processBlock (block, midi);
            pos += kBlock;
        }
        juce::MessageManager::getInstance()->runDispatchLoopUntil (16);
    }

    auto image = editor->createComponentSnapshot (editor->getLocalBounds(), true, scale);
    if (tipAt.x >= 0)
    {
        auto* c = editor->getComponentAt (tipAt);
        auto* client = dynamic_cast<juce::TooltipClient*> (c);
        const auto tip = client != nullptr ? client->getTooltip() : juce::String();
        if (tip.isNotEmpty())
        {
            auto& lf = editor->getLookAndFeel();
            const auto b = lf.getTooltipBounds (tip, tipAt, editor->getLocalBounds());
            juce::Graphics g (image);
            g.addTransform (juce::AffineTransform::scale (scale));
            g.setColour (juce::Colours::red);
            g.fillEllipse (juce::Rectangle<float> (8.0f, 8.0f).withCentre (tipAt.toFloat())); // マウスの位置
            g.setOrigin (b.getPosition());
            lf.drawTooltip (g, tip, b.getWidth(), b.getHeight());
        }
    }
    const juce::File outFile { juce::String (juce::CharPointer_UTF8 (argv[2])) };
    outFile.deleteFile();
    juce::FileOutputStream out (outFile);
    juce::PNGImageFormat png;
    if (! out.openedOk() || ! png.writeImageToStream (image, out))
    {
        std::printf ("cannot write %s\n", argv[2]);
        return 1;
    }
    editor = nullptr;
    return 0;
}

// Windows ではコマンドラインの引数を UTF-8 にして渡す（日本語のファイル名を読めるように）
#ifdef _WIN32
int wmain (int argc, wchar_t** wargv)
{
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i)
        args.push_back (juce::String (wargv[i]).toStdString());
    std::vector<char*> ptrs;
    for (auto& a : args)
        ptrs.push_back (a.data());
    return run (argc, ptrs.data());
}
#else
int main (int argc, char** argv)
{
    return run (argc, argv);
}
#endif
