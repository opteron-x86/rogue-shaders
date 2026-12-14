#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace streamlod::detail
{
// Several path lists share long prefixes such as meshes\\ or \\clutter\\.
// Index the last three bytes instead. Scan the path once per list, then
// verify the entire candidate on a hit, including hash collisions.
template <std::size_t N>
class PathPatterns
{
public:
    constexpr explicit PathPatterns(const std::string_view (&patterns)[N]) : patterns_(patterns)
    {
        static_assert(N < 256);
        for (std::size_t i = 0; i < N; ++i)
        {
            const auto pattern = patterns[i];
            if (pattern.size() < 3)
            {
                fallback_ = true;
                return;
            }
            auto& head = heads_[Hash(pattern.data() + pattern.size() - 3)];
            next_[i] = head;
            head = static_cast<std::uint8_t>(i + 1);
        }
    }

    [[nodiscard]] bool Contains(std::string_view path) const noexcept
    {
        if (fallback_)
        {
            for (auto pattern : patterns_)
                if (path.find(pattern) != std::string_view::npos)
                    return true;
            return false;
        }
        for (std::size_t end = 3; end <= path.size(); ++end)
        {
            const auto key = Hash(path.data() + end - 3);
            for (auto id = heads_[key]; id != 0; id = next_[id - 1])
            {
                const auto pattern = patterns_[id - 1];
                if (end >= pattern.size() && path.substr(end - pattern.size(), pattern.size()) == pattern)
                    return true;
            }
        }
        return false;
    }

private:
    [[nodiscard]] static constexpr std::uint8_t Hash(const char* p) noexcept
    {
        return static_cast<std::uint8_t>(p[0] * 31 + p[1] * 17 + p[2]);
    }

    const std::string_view (&patterns_)[N];
    std::array<std::uint8_t, 256> heads_{};
    std::array<std::uint8_t, N> next_{};
    bool fallback_ = false;
};
}
