#pragma once

namespace rhi::metal
{
    template <typename T>
    struct EncoderBinding
    {
        T value{};
        bool valid = false;

        bool replace(const T &next)
        {
            if (valid && value == next)
                return false;
            value = next;
            valid = true;
            return true;
        }
    };
}
