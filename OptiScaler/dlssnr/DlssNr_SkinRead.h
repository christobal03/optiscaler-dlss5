#pragma once

// Where DLSS 5 itself knows what is skin. In its decoder, at a sixteenth of the picture, there are 256 numbers for every 16 x 16 pixels, and a
// weighted sum of them tells faces, arms and hands from everything else. The finding, the weights (DlssNr_SkinWeights.h) and the way the
// numbers lie in the memory are janblade's (github.com/janblade/OptiScaler-F5-DLSSNR-Multipass, GPL-3.0); how it is read here is our own: from
// outside the model, by a shader, between two of its kernels, in the very place where a pass that borrows from another one takes them
// (NrPassBorrow.h).
//
// This part only looks at the kernels as they go by and says where the numbers are. It knows nothing of the GPU. Anything that is not as
// expected: nothing is read, and nothing of the model is touched either way.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace DlssNrSkinRead
{
struct Found
{
    uint64_t tensor = 0; // its address
    unsigned int cols = 0, rows = 0;
    int bytes = 1; // of one number: 1 or 2
    int net = 0;   // 0 the large network, 1 the small one
    bool uneven = false; // of a size at which the numbers lie in another way: only to be looked at
};

class Reader
{
  public:
    // Before every kernel of an evaluation, in order. launched: it is going to be; with half a pass the others are only named. True: what
    // the last one has written is complete, and this is the moment to read it.
    // unevenToo: with those that cannot be read.
    bool Before(const char* name, const void* params, unsigned int size, const unsigned int (&grid)[3], bool launched, Found& found, bool unevenToo = false)
    {
        if (name == nullptr || std::strncmp(name, "cc_", 3) != 0)
            return false;

        ++_seen;

        if (std::strcmp(name, "cc_cb_clear") == 0)
        {
            *this = {};
            return false;
        }

        const char* at = std::strstr(name, "_fused_swin_");
        int heads = 0, channels = 0, blocks = 0, used = 0;
        const bool swin = at != nullptr && std::sscanf(at + 12, "%dh_%d_%d_%n", &heads, &channels, &blocks, &used) >= 3 && used > 0;
        const char* const role = swin ? at + 12 + used : "";

        // The one after it takes its numbers from there: then they are what they are taken for.
        if (_waits)
        {
            _waits = false;
            uint64_t from = 0;

            if (swin && channels == 128 && std::strncmp(role, "upsample", 8) == 0 && params != nullptr && size >= 8)
                std::memcpy(&from, params, 8);

            if (_uneven && !unevenToo)
                return false;

            const bool right = from != 0 && from == _found.tensor;
            _odd = _odd || !right;

            if (right && launched && !_odd)
            {
                found = _found;
                return true;
            }

            return false;
        }

        if (!swin || channels != 256)
            return false;

        if (std::strncmp(role, "upsample", 8) == 0)
            _chained = 0;
        else if (std::strncmp(role, "chained", 7) == 0)
            _chained += _chained >= 0 ? 1 : 0;
        else if (std::strncmp(role, "outview", 7) == 0)
            Written(name, params, size, grid);

        return false;
    }

    // Kernels since the last beginning; and whether there was one that did not fit.
    unsigned int Seen() const { return _seen; }
    bool Odd() const { return _odd; }
    // All as it is known, but of a size (one in twenty) at which its numbers lie in another way.
    bool Uneven() const { return _uneven; }

  private:
    void Written(const char* name, const void* params, unsigned int size, const unsigned int (&grid)[3])
    {
        // Two of them: not a network that is known.
        if (_written || params == nullptr || size != 88)
        {
            _odd = true;
            return;
        }

        _written = true;
        unsigned char p[88];
        std::memcpy(p, params, sizeof(p));
        Found f;
        std::memcpy(&f.tensor, p + 8, 8);
        std::memcpy(&f.rows, p + 32, 4);
        std::memcpy(&f.cols, p + 36, 4);
        const size_t length = std::strlen(name);
        f.bytes = length > 4 && std::strcmp(name + length - 4, "_fp8") == 0 ? 1 : 2;
        f.net = _chained == 6 ? 0 : _chained == 0 ? 1 : -1;

        const bool sane = f.rows >= 8 && f.cols >= 8 && f.rows <= 512 && f.cols <= 512 && f.rows % 4 == 0 && f.cols % 4 == 0;
        const bool asLaunched = (grid[0] == f.cols / 8 || grid[0] == f.cols / 8 + 1) && (grid[1] == f.rows / 8 || grid[1] == f.rows / 8 + 1) && grid[2] == 1;

        if (!sane || !asLaunched || f.net < 0 || f.tensor == 0 || f.tensor % 16 != 0)
        {
            _odd = true;
            return;
        }

        if (f.rows * f.cols % 32 != 0)
        {
            _uneven = f.uneven = true;
        }

        _found = f, _waits = true;
    }

    Found _found;
    int _chained = -1;
    bool _written = false, _waits = false, _odd = false, _uneven = false;
    unsigned int _seen = 0;
};

// Which weight goes with the k-th number of a token, as they lie in the memory.
inline int WeightOf(int k)
{
    const int j = k & 31;
    return 32 * (k >> 5) + ((j & 1) | (((j >> 2) & 1) << 1) | (((j >> 3) & 1) << 2) | (((j >> 1) & 1) << 3) | (j & 16));
}

// Where the k-th number of a token lies: 16 bytes of each token together, 32 tokens in a row.
inline size_t ByteOf(unsigned int tokens, unsigned int token, unsigned int k, int bytes)
{
    const unsigned int tile = bytes == 1 ? k >> 4 : k >> 3, in = bytes == 1 ? k & 15 : (k & 7) * 2;
    return ((size_t) tile * (tokens / 32) + (token >> 5)) * 512 + (size_t) (token & 31) * 16 + in;
}

inline float OfByte(unsigned char b)
{
    const int e = (b >> 3) & 15, m = (b & 7) + (e != 0 ? 8 : 0);
    return (b & 128 ? -1.0f : 1.0f) * std::ldexp((float) m, (e > 1 ? e : 1) - 10);
}
} // namespace DlssNrSkinRead
