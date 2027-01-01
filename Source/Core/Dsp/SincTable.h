// 窓（ブラックマン）をかけた sinc の表。断片の伸縮（GrainMaker）と、遅延 0 のモードの断片の読み出しで使う。
#pragma once

#include "MathConstants.h"

#include <array>
#include <cmath>
#include <cstddef>

namespace vcab::shift
{

// ZeroCrossings: 片側の幅（標本数）、Resolution: 1 標本の間の刻み
template <int ZeroCrossings, int Resolution>
class SincTable
{
public:
    static constexpr int kSize = ZeroCrossings * Resolution;

    SincTable()
    {
        for (size_t i = 0; i < table.size(); ++i)
        {
            const double x = static_cast<double> (i) / Resolution;
            if (x >= ZeroCrossings)
                continue; // 端から先は 0
            const double s = i == 0 ? 1.0 : std::sin (kPi * x) / (kPi * x);
            const double t = x / ZeroCrossings;
            table[i] = static_cast<float> (s * (0.42 + 0.5 * std::cos (kPi * t) + 0.08 * std::cos (2.0 * kPi * t)));
        }
    }

    // pos: 中心からの離れ（0 以上）× Resolution
    float at (float pos) const
    {
        const int i = static_cast<int> (pos);
        if (i >= kSize)
            return 0.0f;
        const float a = table[static_cast<size_t> (i)];
        return a + (pos - static_cast<float> (i)) * (table[static_cast<size_t> (i + 1)] - a);
    }

private:
    std::array<float, static_cast<size_t> (kSize + 2)> table {};
};

} // namespace vcab::shift
