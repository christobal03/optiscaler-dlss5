#pragma once

// A recording in one file, a third of its size: textures of 32 or 64 bits a texel, split into their numbers, each less the
// one to its left, high and low bytes apart, then deflated. Read back by the bench. A zlib stream
// each, so that anything reads it.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace DlssNr
{

class Deflate
{
  public:
    // A zlib stream.
    static std::vector<uint8_t> Pack(const std::vector<uint8_t>& in)
    {
        Deflate d;
        d.Run(in);
        return std::move(d._out);
    }

  private:
    static constexpr int kHash = 16384;
    static constexpr int kTries = 6;

    std::vector<uint8_t> _out;
    uint32_t _bits = 0;
    int _count = 0;

    void Add(uint32_t code, int bits)
    {
        _bits |= code << _count;
        _count += bits;

        while (_count >= 8)
        {
            _out.push_back((uint8_t) _bits);
            _bits >>= 8;
            _count -= 8;
        }
    }

    static uint32_t Turned(uint32_t code, int bits)
    {
        uint32_t r = 0;

        while (bits--)
        {
            r = (r << 1) | (code & 1);
            code >>= 1;
        }

        return r;
    }

    void Run(const std::vector<uint8_t>& in);

    // Codes made for the block, as most of what a difference holds is a handful of values.
    struct Token
    {
        uint16_t length; // 0: a byte, in distance
        uint16_t distance;
    };

    static std::vector<uint8_t> Lengths(const std::vector<uint32_t>& counts, int most);
    static std::vector<uint32_t> Codes(const std::vector<uint8_t>& lengths);
    void Block(const std::vector<Token>& tokens, bool last);
};

inline std::vector<uint8_t> Deflate::Lengths(const std::vector<uint32_t>& counts, int most)
{
    const size_t n = counts.size();
    std::vector<uint8_t> lengths(n, 0);
    std::vector<uint32_t> weight = counts;

    for (;;)
    {
        struct Node
        {
            uint64_t weight;
            int left, right;
        };

        std::vector<Node> nodes;
        std::vector<int> heap;
        std::vector<int> leaf;

        for (size_t i = 0; i < n; ++i)
            if (weight[i] > 0)
                nodes.push_back({ weight[i], -1, -1 }), leaf.push_back((int) i);

        if (nodes.size() == 1)
        {
            lengths[leaf[0]] = 1;
            return lengths;
        }

        for (int i = 0; i < (int) nodes.size(); ++i)
            heap.push_back(i);

        auto more = [&nodes](int a, int b) { return nodes[a].weight > nodes[b].weight; };
        std::make_heap(heap.begin(), heap.end(), more);

        while (heap.size() > 1)
        {
            std::pop_heap(heap.begin(), heap.end(), more);
            const int a = heap.back();
            heap.pop_back();
            std::pop_heap(heap.begin(), heap.end(), more);
            const int b = heap.back();
            heap.pop_back();
            nodes.push_back({ nodes[a].weight + nodes[b].weight, a, b });
            heap.push_back((int) nodes.size() - 1);
            std::push_heap(heap.begin(), heap.end(), more);
        }

        // Children come before their parent: from the root down.
        std::vector<int> depth(nodes.size(), 0);
        int deepest = 0;

        for (int i = (int) nodes.size() - 1; i >= 0; --i)
        {
            if (nodes[i].left >= 0)
                depth[nodes[i].left] = depth[nodes[i].right] = depth[i] + 1;
            else
                lengths[leaf[i]] = (uint8_t) std::min(depth[i], 255), deepest = std::max(deepest, depth[i]);
        }

        if (deepest <= most)
            return lengths;

        // Too long a code for the rarest: flatter counts.
        for (auto& w : weight)
            w = w > 0 ? w / 2 + 1 : 0;
    }
}

inline std::vector<uint32_t> Deflate::Codes(const std::vector<uint8_t>& lengths)
{
    uint32_t count[16] {}, next[16] {};

    for (uint8_t l : lengths)
        ++count[l];

    count[0] = 0;

    for (int b = 1; b < 16; ++b)
        next[b] = (next[b - 1] + count[b - 1]) << 1;

    std::vector<uint32_t> codes(lengths.size(), 0);

    for (size_t i = 0; i < lengths.size(); ++i)
        if (lengths[i] > 0)
            codes[i] = Turned(next[lengths[i]]++, lengths[i]);

    return codes;
}

inline void Deflate::Block(const std::vector<Token>& tokens, bool last)
{
    static const uint16_t kLen[] = { 3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                     31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258, 259 };
    static const uint8_t kLenBits[] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static const uint16_t kDist[] = { 1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,  193,
                                      257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577, 32768 };
    static const uint8_t kDistBits[] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
    auto lengthOf = [](int l)
    {
        int j = 0;

        while (l > kLen[j + 1] - 1)
            ++j;

        return j;
    };
    auto distanceOf = [](int d)
    {
        int j = 0;

        while (j < 29 && d > kDist[j + 1] - 1)
            ++j;

        return j;
    };

    std::vector<uint32_t> literals(286, 0), distances(30, 0);
    literals[256] = 1;

    for (const Token& t : tokens)
    {
        if (t.length == 0)
            ++literals[t.distance];
        else
            ++literals[257 + lengthOf(t.length)], ++distances[distanceOf(t.distance)];
    }

    if (std::count(distances.begin(), distances.end(), 0u) == 30)
        distances[0] = 1;

    const auto ll = Lengths(literals, 15), dl = Lengths(distances, 15);
    const auto lc = Codes(ll), dc = Codes(dl);

    // The lengths of the codes, written plainly: 286 and 30 of them, without runs.
    std::vector<uint32_t> used(19, 0);

    for (uint8_t l : ll)
        ++used[l];

    for (uint8_t l : dl)
        ++used[l];

    const auto ul = Lengths(used, 7);
    const auto uc = Codes(ul);
    static const uint8_t kOrder[] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };

    Add(last ? 1 : 0, 1);
    Add(2, 2);
    Add(286 - 257, 5);
    Add(30 - 1, 5);
    Add(19 - 4, 4);

    for (uint8_t o : kOrder)
        Add(ul[o], 3);

    for (uint8_t l : ll)
        Add(uc[l], ul[l]);

    for (uint8_t l : dl)
        Add(uc[l], ul[l]);

    for (const Token& t : tokens)
    {
        if (t.length == 0)
        {
            Add(lc[t.distance], ll[t.distance]);
            continue;
        }

        const int l = lengthOf(t.length), d = distanceOf(t.distance);
        Add(lc[257 + l], ll[257 + l]);

        if (kLenBits[l] > 0)
            Add(t.length - kLen[l], kLenBits[l]);

        Add(dc[d], dl[d]);

        if (kDistBits[d] > 0)
            Add(t.distance - kDist[d], kDistBits[d]);
    }

    Add(lc[256], ll[256]);
}

inline void Deflate::Run(const std::vector<uint8_t>& in)
{
    _out.reserve(in.size() / 2);
    _out.push_back(0x78);
    _out.push_back(0x5e);

    const int n = (int) in.size();
    std::vector<int> head(kHash, -1), before(32768, -1);
    std::vector<Token> tokens;
    tokens.reserve(65536);
    auto hash = [&in](int i)
    { return (int) (((in[i] | in[i + 1] << 8 | in[i + 2] << 16) * 2654435761u) >> 18); };
    auto remember = [&](int i)
    {
        const int h = hash(i);
        before[i & 32767] = head[h];
        head[h] = i;
    };

    for (int i = 0; i < n;)
    {
        int best = 0, from = 0;

        if (i + 3 < n)
        {
            int at = head[hash(i)];

            for (int tries = kTries; tries > 0 && at >= 0 && i - at < 32768; --tries)
            {
                int l = 0;

                while (l < 258 && i + l < n && in[at + l] == in[i + l])
                    ++l;

                if (l > best)
                    best = l, from = at;

                if (l >= 128)
                    break;

                const int earlier = before[at & 32767];

                if (earlier >= at)
                    break;

                at = earlier;
            }
        }

        // Three alike cost more than their three codes when the codes are short.
        if (best < 5)
            best = 0;

        if (best > 0)
            tokens.push_back({ (uint16_t) best, (uint16_t) (i - from) });
        else
            tokens.push_back({ 0, in[i] });

        const int step = std::max(best, 1);

        for (int k = 0; k < step; k += best > 32 ? 4 : 1)
            if (i + k + 3 < n)
                remember(i + k);

        i += step;

        if (tokens.size() >= 65000 && i < n)
        {
            Block(tokens, false);
            tokens.clear();
        }
    }

    Block(tokens, true);

    while (_count > 0)
        Add(0, 1);

    uint32_t s1 = 1, s2 = 0;

    for (int i = 0; i < n; ++i)
    {
        s1 += in[i];
        s2 += s1;

        if ((i & 4095) == 4095 || i == n - 1)
            s1 %= 65521, s2 %= 65521;
    }

    for (uint32_t v : { s2 >> 8, s2, s1 >> 8, s1 })
        _out.push_back((uint8_t) v);
}

class ClipWriter
{
  public:
    enum class Kind : uint32_t
    {
        R11G11B10 = 1,
        R10G10B10 = 2,
        Four16 = 3,
        Text = 4,
    };

    // No file goes past this: larger ones cannot be sent for analysis. What is left goes on in clip-b.nrclip, then -c.
    static constexpr uint64_t kMost = 380'000'000;

    explicit ClipWriter(const std::filesystem::path& path) : _path(path) { Open(path); }

    bool Good() const { return _good && _file.good(); }

    // A texture as it goes into the file. The slow part, for as many threads as one likes.
    static std::vector<uint8_t> Packed(Kind kind, uint32_t width, uint32_t height, const uint8_t* data, size_t pitch)
    {
        const int channels = kind == Kind::Four16 ? 4 : 3;
        const size_t texels = (size_t) width * height;
        std::vector<uint8_t> bytes(texels * channels * 2);
        std::vector<uint16_t> above(width), now(width);

        for (int c = 0; c < channels; ++c)
        {
            uint8_t* low = bytes.data() + texels * (2 * c);
            uint8_t* high = low + texels;
            std::fill(above.begin(), above.end(), (uint16_t) 0);

            for (uint32_t y = 0; y < height; ++y)
            {
                const uint8_t* row = data + y * pitch;

                for (uint32_t x = 0; x < width; ++x)
                {
                    // Half floats, to a part in 512, the third to one in 1024: the rest is noise that does not pack.
                    if (kind == Kind::Four16)
                        now[x] = c == 2 ? Rounded<1>(((const uint16_t*) row)[x * 4 + c])
                                        : Rounded<2>(((const uint16_t*) row)[x * 4 + c]);
                    else
                    {
                        const uint32_t v = ((const uint32_t*) row)[x];
                        now[x] = kind == Kind::R11G11B10 ? (uint16_t) (c == 0 ? v & 2047 : c == 1 ? (v >> 11) & 2047 : v >> 22)
                                                         : (uint16_t) ((v >> (10 * c)) & 1023);
                    }
                }

                for (uint32_t x = 0; x < width; ++x)
                {
                    const int16_t d = (int16_t) (now[x] - (x > 0 ? now[x - 1] : above[0]));
                    const uint16_t z = (uint16_t) ((d << 1) ^ (d >> 15));
                    *low++ = (uint8_t) z;
                    *high++ = (uint8_t) (z >> 8);
                }

                std::swap(above, now);
            }
        }

        return bytes.empty() ? std::vector<uint8_t>() : Deflate::Pack(bytes);
    }

    void Texture(const char* name, uint32_t frame, Kind kind, uint32_t width, uint32_t height, const uint8_t* data, size_t pitch)
    {
        Append(name, frame, kind, width, height, Packed(kind, width, height, data, pitch));
    }

    void Text(const char* name, const std::string& text)
    {
        const std::vector<uint8_t> bytes(text.begin(), text.end());
        Append(name, 0, Kind::Text, (uint32_t) text.size(), 1, bytes.empty() ? bytes : Deflate::Pack(bytes));
    }

    // What Packed made of a texture.
    void Append(const char* name, uint32_t frame, Kind kind, uint32_t width, uint32_t height, const std::vector<uint8_t>& packed)
    {
        if (_written + 36 + packed.size() > kMost)
        {
            std::filesystem::path next = _path;
            next.replace_extension();
            next += std::string("-") + (char) ('a' + _parts.size()) + ".nrclip";
            Open(next);
        }

        _written += 36 + packed.size();
        char label[16] {};
        snprintf(label, sizeof(label), "%s", name);
        const uint32_t head[5] = { frame, (uint32_t) kind, width, height, (uint32_t) packed.size() };
        _file.write(label, sizeof(label));
        _file.write((const char*) head, sizeof(head));
        _file.write((const char*) packed.data(), (std::streamsize) packed.size());
    }

    // Under their own names only once all is written, the first last: it stands for the whole.
    bool Finish()
    {
        const bool good = Good();
        _file.close();
        std::error_code error;

        if (!good)
            return false;

        for (size_t i = _parts.size(); i-- > 0 && !error;)
            std::filesystem::rename(Unfinished(_parts[i]), _parts[i], error);

        return !error;
    }

  private:
    // The magnitude, without its last bits; the largest as they are.
    template <int Bits> static uint16_t Rounded(uint16_t v)
    {
        const uint32_t size = v & 0x7fff;

        if (size >= 0x7bfc)
            return v;

        return (uint16_t) ((v & 0x8000) | ((size + (1u << (Bits - 1))) & ~((1u << Bits) - 1)));
    }

    static std::filesystem::path Unfinished(std::filesystem::path path)
    {
        path += ".part";
        return path;
    }

    void Open(const std::filesystem::path& path)
    {
        if (_file.is_open())
        {
            _good = _good && _file.good();
            _file.close();
        }

        _parts.push_back(path);
        _file.open(Unfinished(path), std::ios::binary);
        _file.write("NRCLIP1\n", 8);
        _written = 8;
    }

    std::filesystem::path _path;
    std::vector<std::filesystem::path> _parts;
    uint64_t _written = 0;
    bool _good = true;
    std::ofstream _file;
};

} // namespace DlssNr
