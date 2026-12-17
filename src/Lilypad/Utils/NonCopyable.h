#pragma once

namespace lilypad
{

    class NonCopyable
    {
    public:
        NonCopyable() = default;
        NonCopyable(const NonCopyable &) = delete;

        void operator=(const NonCopyable &) = delete;
    };

}
