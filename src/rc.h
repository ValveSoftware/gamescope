#pragma once

// Lilypad's headers count on its precompiled header for these.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <sys/types.h>
#include <type_traits>

#include <Lilypad/Core/Types.h>
#include <Lilypad/Utils/Rc.h>

namespace gamescope
{
    using lilypad::IRcObject;
    using lilypad::RcObjectOverridable;
    using lilypad::RcObject;
    using lilypad::Rc;
    using lilypad::PrivateRc;
}
