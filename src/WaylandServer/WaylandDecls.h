#pragma once

namespace lilypad
{
    class WaylandResource;
    struct WaylandResourceDesc;

    template <typename... Types>
	class WaylandProtocol;
}

namespace gamescope::WaylandServer
{
    using lilypad::WaylandResource;
    using lilypad::WaylandResourceDesc;
    using lilypad::WaylandProtocol;

    class CLinuxDrmSyncobjManager;
    class CLinuxDrmSyncobjSurface;
    class CLinuxDrmSyncobjTimeline;
    using CLinuxDrmSyncobj = WaylandProtocol<CLinuxDrmSyncobjManager>;

    class CReshadeManager;
    using CReshade = WaylandProtocol<CReshadeManager>;

    class CGamescopeActionBindingManager;
    using CGamescopeActionBindingProtocol = WaylandProtocol<CGamescopeActionBindingManager>;

    class CGamescopeLimiter;
    using CGamescopeLimiterProtocol = WaylandProtocol<CGamescopeLimiter>;

}
