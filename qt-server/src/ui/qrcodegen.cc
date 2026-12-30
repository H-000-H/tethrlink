#include "ui/qrcodegen.hh"

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdlib>

namespace tl::ui
{
    namespace
    {
        constexpr int kMinVersion = 1;
        constexpr int kMaxVersion = 20;

        // ISO/IEC 18004 Table 9 — 纠错级别 M（15% 容错），版本 1..20
        // { ecCodewordsPerBlock, numBlocks }
        constexpr std::array<std::pair<int, int>, kMaxVersion + 1> kEcTableM = {{
            {0, 0},    // unused [0]
            {10, 1},   // V1
            {16, 1},   // V2
            {26, 1},   // V3
            {18, 2},   // V4
            {24, 2},   // V5
            {16, 4},   // V6
            {18, 4},   // V7
            {22, 4},   // V8
            {22, 5},   // V9
            {26, 5},   // V10
            {30, 5},   // V11
            {22, 8},   // V12
            {22, 9},   // V13
            {24, 9},   // V14
            {24, 10},  // V15
            {28, 10},  // V16
            {28, 11},  // V17
            {26, 13},  // V18
            {26, 14},  // V19
            {26, 16},  // V20
        }};

        [[nodiscard]] auto rawDataModules(int ver) noexcept -> int
        {
            int res = (16 * ver + 128) * ver + 64;
            if (ver >= 2)
            {
                const int numAlign = ver / 7 + 2;
                res -= (25 * numAlign - 10) * numAlign - 55;
                if (ver >= 7)
                    res -= 36;
            }
            return res;
        }

        [[nodiscard]] auto dataCodewordsM(int ver) noexcept -> int
        {
            const int total = rawDataModules(ver) / 8;
            const auto [ecPerBlk, numBlks] = kEcTableM[static_cast<std::size_t>(ver)];
            return total - ecPerBlk * numBlks;
        }

        [[nodiscard]] auto alignmentPositions(int ver) -> std::vector<int>
        {
            if (ver == 1)
                return {};
            const int numAlign = ver / 7 + 2;
            const int step = (ver * 4 + numAlign * 2 + 1) / (numAlign * 2 - 2) * 2;
            std::vector<int> pos;
            pos.reserve(static_cast<std::size_t>(numAlign));
            pos.push_back(6);
            for (int i = 0, p = ver * 4 + 10; i < numAlign - 1; ++i, p -= step)
                pos.push_back(p);
            std::sort(pos.begin(), pos.end());
            return pos;
        }

        [[nodiscard]] auto gfMul(std::uint8_t x, std::uint8_t y) noexcept -> std::uint8_t
        {
            int z = 0;
            for (int i = 7; i >= 0; --i)
            {
                z = (z << 1) ^ ((z >> 7) * 0x11D);
                z ^= ((y >> i) & 1) * x;
            }
            return static_cast<std::uint8_t>(z);
        }

        [[nodiscard]] auto rsGenerator(int degree) -> std::vector<std::uint8_t>
        {
            std::vector<std::uint8_t> coef(static_cast<std::size_t>(degree), 0);
            coef.back() = 1;
            std::uint8_t root = 1;
            for (int i = 0; i < degree; ++i)
            {
                for (std::size_t j = 0; j < coef.size(); ++j)
                {
                    coef[j] = gfMul(coef[j], root);
                    if (j + 1 < coef.size())
                        coef[j] ^= coef[j + 1];
                }
                root = gfMul(root, 0x02);
            }
            return coef;
        }

        [[nodiscard]] auto rsRemainder(std::span<const std::uint8_t> data,
                                       const std::vector<std::uint8_t> &gen)
            -> std::vector<std::uint8_t>
        {
            std::vector<std::uint8_t> rem(gen.size(), 0);
            for (std::uint8_t b : data)
            {
                const std::uint8_t factor = b ^ rem[0];
                rem.erase(rem.begin());
                rem.push_back(0);
                for (std::size_t i = 0; i < gen.size(); ++i)
                    rem[i] ^= gfMul(gen[i], factor);
            }
            return rem;
        }

        void appendBits(std::vector<std::uint8_t> &bits, std::uint32_t val, int len)
        {
            for (int i = len - 1; i >= 0; --i)
                bits.push_back(static_cast<std::uint8_t>((val >> i) & 1u));
        }

        class Grid
        {
        public:
            explicit Grid(int version)
                : version_(version),
                  size_(version * 4 + 17),
                  modules_(static_cast<std::size_t>(size_ * size_), 0),
                  isFunc_(static_cast<std::size_t>(size_ * size_), 0)
            {
            }

            [[nodiscard]] auto size() const noexcept -> int { return size_; }

            void setFunc(int x, int y, bool dark) noexcept
            {
                const auto idx = static_cast<std::size_t>(y * size_ + x);
                modules_[idx] = dark ? 1 : 0;
                isFunc_[idx] = 1;
            }

            [[nodiscard]] auto at(int x, int y) const noexcept -> bool
            {
                return modules_[static_cast<std::size_t>(y * size_ + x)] != 0;
            }

            void drawFunctionPatterns()
            {
                // Timing patterns
                for (int i = 0; i < size_; ++i)
                {
                    setFunc(6, i, (i % 2) == 0);
                    setFunc(i, 6, (i % 2) == 0);
                }

                // Finder patterns (3 corners)
                drawFinder(3, 3);
                drawFinder(size_ - 4, 3);
                drawFinder(3, size_ - 4);

                // Alignment patterns
                const auto pos = alignmentPositions(version_);
                const int n = static_cast<int>(pos.size());
                for (int i = 0; i < n; ++i)
                {
                    for (int j = 0; j < n; ++j)
                    {
                        if ((i == 0 && j == 0) || (i == 0 && j == n - 1)
                            || (i == n - 1 && j == 0))
                        {
                            continue;
                        }
                        drawAlignment(pos[static_cast<std::size_t>(i)],
                                      pos[static_cast<std::size_t>(j)]);
                    }
                }

                // Placeholder format & version patterns so data placement skips them
                drawFormatBits(0);
                drawVersionBits();
            }

            void drawFormatBits(int mask)
            {
                // EC Level M = 0b00 (ISO/IEC 18004 Table 12)
                const int data = (0 << 3) | (mask & 7);
                int rem = data;
                for (int i = 0; i < 10; ++i)
                    rem = (rem << 1) ^ ((rem >> 9) * 0x537);
                const int bits = ((data << 10) | rem) ^ 0x5412;

                for (int i = 0; i <= 5; ++i)
                    setFunc(8, i, ((bits >> i) & 1) != 0);
                setFunc(8, 7, ((bits >> 6) & 1) != 0);
                setFunc(8, 8, ((bits >> 7) & 1) != 0);
                setFunc(7, 8, ((bits >> 8) & 1) != 0);
                for (int i = 9; i < 15; ++i)
                    setFunc(14 - i, 8, ((bits >> i) & 1) != 0);

                for (int i = 0; i < 8; ++i)
                    setFunc(size_ - 1 - i, 8, ((bits >> i) & 1) != 0);
                for (int i = 8; i < 15; ++i)
                    setFunc(8, size_ - 15 + i, ((bits >> i) & 1) != 0);
                setFunc(8, size_ - 8, true);  // Fixed dark module
            }

            void drawCodewords(const std::vector<std::uint8_t> &codewords)
            {
                std::size_t bitIdx = 0;
                const std::size_t totalBits = codewords.size() * 8;
                for (int right = size_ - 1; right >= 1; right -= 2)
                {
                    if (right == 6)
                        right = 5;
                    for (int vert = 0; vert < size_; ++vert)
                    {
                        for (int j = 0; j < 2; ++j)
                        {
                            const int x = right - j;
                            const bool upward = ((right + 1) & 2) == 0;
                            const int y = upward ? (size_ - 1 - vert) : vert;
                            const auto idx = static_cast<std::size_t>(y * size_ + x);
                            if (isFunc_[idx] == 0 && bitIdx < totalBits)
                            {
                                const std::uint8_t b = codewords[bitIdx >> 3];
                                modules_[idx] = static_cast<std::uint8_t>((b >> (7 - (bitIdx & 7)))
                                                                          & 1u);
                                ++bitIdx;
                            }
                        }
                    }
                }
            }

            void applyMask(int mask) noexcept
            {
                for (int y = 0; y < size_; ++y)
                {
                    for (int x = 0; x < size_; ++x)
                    {
                        const auto idx = static_cast<std::size_t>(y * size_ + x);
                        if (isFunc_[idx] != 0)
                            continue;
                        bool inv = false;
                        switch (mask)
                        {
                        case 0: inv = ((x + y) % 2) == 0; break;
                        case 1: inv = (y % 2) == 0; break;
                        case 2: inv = (x % 3) == 0; break;
                        case 3: inv = ((x + y) % 3) == 0; break;
                        case 4: inv = ((x / 3 + y / 2) % 2) == 0; break;
                        case 5: inv = ((x * y) % 2 + (x * y) % 3) == 0; break;
                        case 6: inv = (((x * y) % 2 + (x * y) % 3) % 2) == 0; break;
                        case 7: inv = (((x + y) % 2 + (x * y) % 3) % 2) == 0; break;
                        default: break;
                        }
                        if (inv)
                            modules_[idx] ^= 1u;
                    }
                }
            }

            [[nodiscard]] auto penaltyScore() const noexcept -> int
            {
                int penalty = 0;

                // Rule 1: Adjacent modules in row/column with same color
                for (int y = 0; y < size_; ++y)
                {
                    bool runColor = false;
                    int runLen = 0;
                    for (int x = 0; x < size_; ++x)
                    {
                        const bool c = at(x, y);
                        if (c == runColor)
                        {
                            ++runLen;
                            if (runLen == 5)
                                penalty += 3;
                            else if (runLen > 5)
                                penalty += 1;
                        }
                        else
                        {
                            runColor = c;
                            runLen = 1;
                        }
                    }
                }
                for (int x = 0; x < size_; ++x)
                {
                    bool runColor = false;
                    int runLen = 0;
                    for (int y = 0; y < size_; ++y)
                    {
                        const bool c = at(x, y);
                        if (c == runColor)
                        {
                            ++runLen;
                            if (runLen == 5)
                                penalty += 3;
                            else if (runLen > 5)
                                penalty += 1;
                        }
                        else
                        {
                            runColor = c;
                            runLen = 1;
                        }
                    }
                }

                // Rule 2: 2x2 blocks of same color
                for (int y = 0; y < size_ - 1; ++y)
                {
                    for (int x = 0; x < size_ - 1; ++x)
                    {
                        const bool c = at(x, y);
                        if (c == at(x + 1, y) && c == at(x, y + 1) && c == at(x + 1, y + 1))
                            penalty += 3;
                    }
                }

                // Rule 3: Finder-like 1:1:3:1:1 patterns in rows and columns
                auto checkFinderLike = [](std::uint32_t bits) noexcept -> bool {
                    return (bits == 0b10111010000u) || (bits == 0b00001011101u);
                };
                for (int y = 0; y < size_; ++y)
                {
                    std::uint32_t bits = 0;
                    for (int x = 0; x < size_; ++x)
                    {
                        bits = ((bits << 1) | (at(x, y) ? 1u : 0u)) & 0x7FFu;
                        if (x >= 10 && checkFinderLike(bits))
                            penalty += 40;
                    }
                }
                for (int x = 0; x < size_; ++x)
                {
                    std::uint32_t bits = 0;
                    for (int y = 0; y < size_; ++y)
                    {
                        bits = ((bits << 1) | (at(x, y) ? 1u : 0u)) & 0x7FFu;
                        if (y >= 10 && checkFinderLike(bits))
                            penalty += 40;
                    }
                }

                // Rule 4: Balance of dark and light modules
                int dark = 0;
                for (std::uint8_t m : modules_)
                    dark += (m != 0) ? 1 : 0;
                const int total = size_ * size_;
                const int k = (std::abs(dark * 20 - total * 10) + total - 1) / total - 1;
                if (k > 0)
                    penalty += k * 10;

                return penalty;
            }

            [[nodiscard]] auto takeModules() && noexcept -> std::vector<std::uint8_t>
            {
                return std::move(modules_);
            }

        private:
            void drawFinder(int cx, int cy) noexcept
            {
                for (int dy = -4; dy <= 4; ++dy)
                {
                    for (int dx = -4; dx <= 4; ++dx)
                    {
                        const int x = cx + dx;
                        const int y = cy + dy;
                        if (x < 0 || y < 0 || x >= size_ || y >= size_)
                            continue;
                        const int dist = std::max(std::abs(dx), std::abs(dy));
                        setFunc(x, y, dist != 2 && dist != 4);
                    }
                }
            }

            void drawAlignment(int cx, int cy) noexcept
            {
                for (int dy = -2; dy <= 2; ++dy)
                {
                    for (int dx = -2; dx <= 2; ++dx)
                    {
                        const int dist = std::max(std::abs(dx), std::abs(dy));
                        setFunc(cx + dx, cy + dy, dist != 1);
                    }
                }
            }

            void drawVersionBits() noexcept
            {
                if (version_ < 7)
                    return;
                int rem = version_;
                for (int i = 0; i < 12; ++i)
                    rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
                const int bits = (version_ << 12) | rem;
                for (int i = 0; i < 18; ++i)
                {
                    const bool dark = ((bits >> i) & 1) != 0;
                    const int a = size_ - 11 + (i % 3);
                    const int b = i / 3;
                    setFunc(a, b, dark);
                    setFunc(b, a, dark);
                }
            }

            int version_;
            int size_;
            std::vector<std::uint8_t> modules_;
            std::vector<std::uint8_t> isFunc_;
        };

    }  // namespace

    auto SimpleQrCode::encodeBytes(std::span<const std::uint8_t> data) -> SimpleQrCode
    {
        SimpleQrCode out;
        if (data.empty())
            return out;

        // 选择能容纳 Byte 模式的最小版本
        int ver = 0;
        for (int v = kMinVersion; v <= kMaxVersion; ++v)
        {
            const int ccBits = (v <= 9) ? 8 : 16;
            const std::size_t needBits = 4u + static_cast<std::size_t>(ccBits) + data.size() * 8u;
            const std::size_t capBits = static_cast<std::size_t>(dataCodewordsM(v)) * 8u;
            if (needBits <= capBits)
            {
                ver = v;
                break;
            }
        }
        if (ver == 0)
            return out;

        const int dataCapBytes = dataCodewordsM(ver);
        const int ccBits = (ver <= 9) ? 8 : 16;

        std::vector<std::uint8_t> bits;
        bits.reserve(static_cast<std::size_t>(dataCapBytes) * 8u);
        appendBits(bits, 0b0100u, 4);  // Byte mode
        appendBits(bits, static_cast<std::uint32_t>(data.size()), ccBits);
        for (std::uint8_t b : data)
            appendBits(bits, b, 8);

        const std::size_t capBits = static_cast<std::size_t>(dataCapBytes) * 8u;
        const std::size_t term = std::min<std::size_t>(4u, capBits - bits.size());
        appendBits(bits, 0, static_cast<int>(term));
        while ((bits.size() % 8u) != 0)
            bits.push_back(0);

        std::vector<std::uint8_t> dataBytes;
        dataBytes.reserve(static_cast<std::size_t>(dataCapBytes));
        for (std::size_t i = 0; i < bits.size(); i += 8)
        {
            std::uint8_t b = 0;
            for (std::size_t j = 0; j < 8; ++j)
                b = static_cast<std::uint8_t>((b << 1) | bits[i + j]);
            dataBytes.push_back(b);
        }
        for (std::uint8_t pad = 0xEC; static_cast<int>(dataBytes.size()) < dataCapBytes;
             pad = (pad == 0xEC ? 0x11 : 0xEC))
        {
            dataBytes.push_back(pad);
        }

        // Reed-Solomon 分块与交织
        const int totalCw = rawDataModules(ver) / 8;
        const auto [ecLen, numBlks] = kEcTableM[static_cast<std::size_t>(ver)];
        const int numShortBlks = numBlks - (totalCw % numBlks);
        const int shortBlkLen = totalCw / numBlks;
        const auto gen = rsGenerator(ecLen);

        std::vector<std::vector<std::uint8_t>> blocks;
        blocks.reserve(static_cast<std::size_t>(numBlks));
        std::size_t offset = 0;
        for (int i = 0; i < numBlks; ++i)
        {
            const int dataLen = shortBlkLen - ecLen + (i < numShortBlks ? 0 : 1);
            std::vector<std::uint8_t> blk(dataBytes.begin() + static_cast<std::ptrdiff_t>(offset),
                                          dataBytes.begin()
                                              + static_cast<std::ptrdiff_t>(offset + dataLen));
            offset += static_cast<std::size_t>(dataLen);
            const auto ecc = rsRemainder(blk, gen);
            if (i < numShortBlks)
                blk.push_back(0);  // 对齐短块，交织时跳过该占位字节
            blk.insert(blk.end(), ecc.begin(), ecc.end());
            blocks.push_back(std::move(blk));
        }

        std::vector<std::uint8_t> interleaved;
        interleaved.reserve(static_cast<std::size_t>(totalCw));
        for (std::size_t i = 0; i < blocks[0].size(); ++i)
        {
            for (int j = 0; j < numBlks; ++j)
            {
                if (i != static_cast<std::size_t>(shortBlkLen - ecLen) || j >= numShortBlks)
                    interleaved.push_back(blocks[static_cast<std::size_t>(j)][i]);
            }
        }

        Grid grid(ver);
        grid.drawFunctionPatterns();
        grid.drawCodewords(interleaved);

        // 评估全部 8 种掩码，挑罚分最低的
        int bestMask = 0;
        int bestPenalty = INT_MAX;
        for (int m = 0; m < 8; ++m)
        {
            grid.applyMask(m);
            grid.drawFormatBits(m);
            const int pen = grid.penaltyScore();
            if (pen < bestPenalty)
            {
                bestPenalty = pen;
                bestMask = m;
            }
            grid.applyMask(m);  // 异或还原
        }
        grid.applyMask(bestMask);
        grid.drawFormatBits(bestMask);

        out.size_ = grid.size();
        out.modules_ = std::move(grid).takeModules();
        return out;
    }

}  // namespace tl::ui
