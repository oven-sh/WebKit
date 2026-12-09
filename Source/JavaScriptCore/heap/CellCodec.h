/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <span>

// A lossless coder for a block of equally sized cells. A word is mostly what the same word was in the last cell that began alike,
// or as far from it as that one was from the one before, or near an address seen a moment ago. Which of these it is goes through
// an adaptive binary range coder.
namespace JSC::CellCodec {

struct Layout {
    uint16_t firstCell;
    uint16_t wordsPerCell;
};

struct Probability {
    static constexpr unsigned bits = 12;

    void update(bool bit) { ofZero = bit ? ofZero - (ofZero >> 4) : ofZero + (((1 << bits) - ofZero) >> 4); }

    uint16_t ofZero { 1 << (bits - 1) };
};

class Encoder {
public:
    static constexpr bool knowsWords = true;

    explicit Encoder(std::span<uint8_t> output)
        : m_output(output)
    {
    }

    bool code(Probability& probability, bool bit)
    {
        uint64_t bound = (m_range >> Probability::bits) * probability.ofZero;
        narrow(bit ? bound : 0, bit ? m_range - bound : bound);
        probability.update(bit);
        return bit;
    }

    uint32_t codeRaw(unsigned count, uint32_t value)
    {
        narrow((m_range >> count) * value, m_range >> count);
        return value;
    }

    std::span<const uint8_t> finish()
    {
        shift();
        shift();
        return m_output.first(m_size <= m_output.size() ? m_size : 0);
    }

private:
    void narrow(uint64_t offset, uint64_t range)
    {
        m_low += offset;
        if (m_low < offset) {
            for (size_t i = std::min(m_size, m_output.size()); i-- && !++m_output[i];) { }
        }
        m_range = range;
        if (!(m_range >> 32))
            shift();
    }

    void shift()
    {
        for (unsigned i = 0; i < 4; ++i, ++m_size, m_low <<= 8) {
            if (m_size < m_output.size())
                m_output[m_size] = m_low >> 56;
        }
        m_range <<= 32;
    }

    std::span<uint8_t> m_output;
    size_t m_size { 0 };
    uint64_t m_low { 0 };
    uint64_t m_range { UINT64_MAX };
};

class Decoder {
public:
    static constexpr bool knowsWords = false;

    explicit Decoder(std::span<const uint8_t> input)
        : m_input(input)
    {
        shift();
        shift();
        m_range = UINT64_MAX;
    }

    bool code(Probability& probability, bool)
    {
        uint64_t bound = (m_range >> Probability::bits) * probability.ofZero;
        bool bit = m_code >= bound;
        narrow(bit ? bound : 0, bit ? m_range - bound : bound);
        probability.update(bit);
        return bit;
    }

    uint32_t codeRaw(unsigned count, uint32_t)
    {
        uint32_t value = m_code / (m_range >> count);
        narrow((m_range >> count) * value, m_range >> count);
        return value;
    }

private:
    void narrow(uint64_t offset, uint64_t range)
    {
        m_code -= offset;
        m_range = range;
        if (!(m_range >> 32))
            shift();
    }

    void shift()
    {
        for (uint8_t byte : m_input.first<4>())
            m_code = m_code << 8 | byte;
        m_input = m_input.subspan<4>();
        m_range <<= 32;
    }

    std::span<const uint8_t> m_input;
    uint64_t m_code { 0 };
    uint64_t m_range { 0 };
};

// The same code runs in both directions: a Decoder ignores the value that it is passed and returns the one that it reads.
template<typename Coder>
class Model {
public:
    explicit Model(Coder& coder)
        : m_coder(coder)
    {
    }

    void code(std::span<uint64_t> words, uintptr_t address, Layout layout)
    {
        m_recent[0] = address;
        size_t kind = 0;
        size_t indexInCell = 0;
        for (size_t i = 0; i < words.size(); ++i) {
            words[i] = codeWord(m_columns[(kind + std::min(indexInCell, maxColumnsOfCell)) % m_columns.size()], Coder::knowsWords ? words[i] : 0);
            if (i < layout.firstCell)
                continue;
            // Storage of a cell begins with any JSValue. A cell begins with its header, which has a type in the sixth byte.
            if (!indexInCell)
                kind = layout.wordsPerCell > 2 && words[i] >> 48 != 0xfffe && (words[i] >> 48 || !words[i] || words[i] >> 35 != address >> 35) ? hash(words[i]) : 64;
            if (++indexInCell == layout.wordsPerCell)
                indexInCell = 0;
        }
    }

private:
    static constexpr size_t maxColumnsOfCell = 32;

    enum Mode : uint8_t { Same, SameStep, BeforeLast, Known, NearLast, NearRecent, Halves, Zero, NumberOfModes };

    struct Column {
        uint64_t last { 0 };
        uint64_t beforeLast { 0 };
        uint8_t mode { Zero };
        uint8_t repeats { 0 };
    };

    template<unsigned bits> using Tree = std::array<Probability, 1 << bits>;

    static uint8_t hash(uint64_t word) { return word * 0x9e3779b97f4a7c15 >> 56; }
    static uint64_t zigzag(int64_t value) { return static_cast<uint64_t>(value) << 1 ^ value >> 63; }
    static int64_t unzigzag(uint64_t value) { return value >> 1 ^ -(value & 1); }
    static unsigned costOf(int64_t step) { return std::bit_width(zigzag(step % 16 ? step : step / 16)); }

    template<size_t size>
    unsigned codeSymbol(std::array<Probability, size>& tree, unsigned symbol)
    {
        unsigned node = 1;
        for (unsigned mask = size / 2; mask; mask /= 2)
            node = node * 2 + m_coder.code(tree[node], symbol & mask);
        return node - size;
    }

    int32_t codeStep(unsigned context, int32_t step)
    {
        int32_t unit = m_coder.code(m_isAligned[context], !(step % 16)) ? 16 : 1;
        uint32_t value = zigzag(step / unit);
        unsigned width = 2 * codeSymbol(m_widths[context], (std::bit_width(value | 1) - 1) / 2) + 2;
        return unzigzag(m_coder.codeRaw(width, value)) * unit;
    }

    Mode chooseMode(const Column& column, uint64_t word, unsigned& nearest) const
    {
        if (word == column.last)
            return Same;
        if (word == 2 * column.last - column.beforeLast)
            return SameStep;
        if (word == column.beforeLast)
            return BeforeLast;
        if (!word)
            return Zero;
        if (word == m_known[hash(word)])
            return Known;
        auto cost = [&](uint64_t base) {
            return word >> 32 == base >> 32 ? costOf(static_cast<int32_t>(word - base)) : 64;
        };
        Mode mode = word >> 32 == column.last >> 32 ? NearLast : Halves;
        unsigned best = cost(column.last);
        for (unsigned i = 0; i < m_recent.size(); ++i) {
            if (cost(m_recent[i]) + 4 < best) {
                best = cost(m_recent[i]) + 4;
                mode = NearRecent;
                nearest = i;
            }
        }
        return mode;
    }

    uint64_t codeWord(Column& column, uint64_t word)
    {
        unsigned nearest = 0;
        unsigned mode = Coder::knowsWords ? chooseMode(column, word, nearest) : Same;
        bool repeats = m_coder.code(m_repeats[column.mode][column.repeats], mode == column.mode);
        if (!repeats)
            column.mode = codeSymbol(m_modes[column.mode], mode);
        column.repeats = (column.repeats * 2 + repeats) % 4;

        auto codeHalf = [&](unsigned context, uint32_t half, uint32_t base) -> uint64_t {
            return base + codeStep(context, half - base);
        };
        auto codeNear = [&](unsigned context, uint64_t base) {
            return base >> 32 << 32 | codeHalf(context, word, base);
        };
        switch (column.mode) {
        case Same:
            return column.last;
        case SameStep:
            word = 2 * column.last - column.beforeLast;
            break;
        case BeforeLast:
            word = column.beforeLast;
            break;
        case Zero:
            word = 0;
            break;
        case Known:
            word = m_known[codeSymbol(m_placesOfKnown, hash(word))];
            break;
        case NearLast:
            word = codeNear(!!(column.last >> 48), column.last);
            break;
        case NearRecent: {
            uint64_t& recent = m_recent[codeSymbol(m_placesOfRecent, nearest)];
            word = codeNear(2, recent);
            (costOf(word - recent) > 12 ? m_recent[++m_nextRecent % m_recent.size()] : recent) = word;
            break;
        }
        case Halves: {
            uint64_t high = codeHalf(3, word >> 32, column.last >> 32);
            word = high << 32 | codeHalf(4, word, column.last);
            m_recent[++m_nextRecent % m_recent.size()] = word;
            break;
        }
        }
        m_known[hash(word)] = word;
        column.beforeLast = column.last;
        column.last = word;
        return word;
    }

    Coder& m_coder;
    std::array<Column, 256> m_columns;
    std::array<uint64_t, 256> m_known { };
    std::array<uint64_t, 16> m_recent { };
    unsigned m_nextRecent { 0 };
    std::array<std::array<Probability, 4>, NumberOfModes> m_repeats;
    std::array<Tree<3>, NumberOfModes> m_modes;
    Tree<8> m_placesOfKnown;
    Tree<4> m_placesOfRecent;
    std::array<Probability, 5> m_isAligned;
    std::array<Tree<4>, 5> m_widths;
};

// Empty if it does not fit.
inline std::span<const uint8_t> encode(std::span<uint64_t> words, uintptr_t address, Layout layout, std::span<uint8_t> output)
{
    Encoder encoder(output);
    Model<Encoder>(encoder).code(words, address, layout);
    return encoder.finish();
}

inline void decode(std::span<const uint8_t> input, uintptr_t address, Layout layout, std::span<uint64_t> words)
{
    Decoder decoder(input);
    Model<Decoder>(decoder).code(words, address, layout);
}

} // namespace JSC::CellCodec
