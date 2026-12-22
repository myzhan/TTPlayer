#pragma once

// 存档 ID，新增样式只追加，不重排。
enum class SpectrumStyle { Bars = 0, Curve = 1, Mirror = 2, Segments = 3 };

constexpr SpectrumStyle spectrumStyleFromInt(int value) {
    switch (value) {
    case int(SpectrumStyle::Curve):
        return SpectrumStyle::Curve;
    case int(SpectrumStyle::Mirror):
        return SpectrumStyle::Mirror;
    case int(SpectrumStyle::Segments):
        return SpectrumStyle::Segments;
    default:
        return SpectrumStyle::Bars;
    }
}
