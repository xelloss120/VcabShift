// 流れにかける FIR。係数を差し替えるときは、前の係数の結果から決まった長さでなめらかに移る（遅延 0 のモードの補正で使う）。
#pragma once

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace vcab::shift
{

class StreamFir
{
public:
    void prepare (int numTaps)
    {
        taps = numTaps;
        current.assign (static_cast<size_t> (taps), 0.0f);
        previous.assign (static_cast<size_t> (taps), 0.0f);
        history.assign (static_cast<size_t> (2 * taps), 0.0f);
        reset();
    }

    void reset()
    {
        std::fill (history.begin(), history.end(), 0.0f);
        pos = 0;
        fade = 0;
        active = previousActive = false;
    }

    int size() const { return taps; }

    // 係数を差し替え始める（前の係数から fadeLength 標本かけて移る）。続けて setActive を呼ばなければ、素通しへ移る
    void beginUpdate (int fadeLength)
    {
        std::swap (current, previous);
        previousActive = active;
        active = false;
        fade = fadeTotal = fadeLength;
    }
    float* coefficients() { return current.data(); } // beginUpdate の後に size() 個を書く
    void setActive() { active = true; }

    // audible が false なら、音を溜めるだけで計算を省く（戻り値は使わない）
    float process (float v, bool audible)
    {
        pos = pos == 0 ? taps - 1 : pos - 1;
        history[static_cast<size_t> (pos)] = v;
        history[static_cast<size_t> (pos + taps)] = v;
        const bool fading = fade > 0;
        const float mix = fading ? static_cast<float> (fade) / static_cast<float> (fadeTotal) : 0.0f; // 前の係数の重み
        if (fading)
            --fade;
        if (! audible || (! active && ! (fading && previousActive)))
            return v;
        const float y = active ? apply (current) : v;
        return fading ? y + mix * ((previousActive ? apply (previous) : v) - y) : y;
    }

private:
    float apply (const std::vector<float>& fir) const
    {
        const float* h = history.data() + pos;
        float y = 0.0f;
        for (int i = 0; i < taps; ++i)
            y += fir[static_cast<size_t> (i)] * h[i];
        return y;
    }

    int taps = 0, pos = 0, fade = 0, fadeTotal = 1;
    bool active = false, previousActive = false;
    std::vector<float> current, previous, history; // history は 2 周分書いて、いつでも続きで読めるようにする
};

} // namespace vcab::shift
