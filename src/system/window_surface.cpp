#include "system/window_surface.hpp"

#include "core/log.h"
#include "wayland/wayland_connection.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"

namespace mpdplayer {

  namespace {
    constexpr Logger kLog("surface");
  }

  struct SiriniaWindowSurface::Decoration {
    zxdg_toplevel_decoration_v1* role = nullptr;
    SiriniaWindowSurface* surface = nullptr;
    std::function<void()> changed;
    bool server = false;
    bool desired = true; // What Sirinia asks for: server-side when set.
    std::uint32_t mode() const {
      return desired ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
                     : ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    }
    void release() {
      if (role) {
        zxdg_toplevel_decoration_v1_destroy(role);
        role = nullptr;
      }
      server = false;
    }
  };

  SiriniaWindowSurface::SiriniaWindowSurface(WaylandConnection& connection)
      : ToplevelSurface(connection), m_decoration(std::make_shared<Decoration>()) {
    m_decoration->surface = this;
    setRoleLifecycleCallbacks(
        [state = m_decoration, &connection](xdg_toplevel* role) {
          if (auto* manager = connection.decorationManager()) {
            state->role = zxdg_decoration_manager_v1_get_toplevel_decoration(manager, role);
            static const zxdg_toplevel_decoration_v1_listener listener{
                .configure =
                    [](void* data, zxdg_toplevel_decoration_v1* /*decoration*/, std::uint32_t mode) {
                      auto& state = *static_cast<Decoration*>(data);
                      const bool server = mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
                      if (state.server != server) {
                        state.server = server;
                        kLog.info("decoration mode granted: {}", server ? "server-side" : "client-side");
                        if (state.changed) {
                          state.changed();
                        } else if (state.surface) {
                          state.surface->requestLayout();
                        }
                      }
                    },
            };
            zxdg_toplevel_decoration_v1_add_listener(state->role, &listener, state.get());
            zxdg_toplevel_decoration_v1_set_mode(state->role, state->mode());
          }
        },
        [state = m_decoration] { state->release(); });
  }

  SiriniaWindowSurface::~SiriniaWindowSurface() {
    m_decoration->surface = nullptr;
    m_decoration->release();
  }

  bool SiriniaWindowSurface::serverDecorated() const { return m_decoration->desired && m_decoration->server; }

  bool SiriniaWindowSurface::supportsSSD() const { return m_decoration->role != nullptr; }

  void SiriniaWindowSurface::setDecorationChangedCallback(std::function<void()> callback) {
    m_decoration->changed = std::move(callback);
  }

  void SiriniaWindowSurface::setUseSSD(bool enabled) {
    if (m_decoration->desired == enabled) {
      return;
    }
    m_decoration->desired = enabled;
    if (m_decoration->role) {
      zxdg_toplevel_decoration_v1_set_mode(m_decoration->role, m_decoration->mode());
    }
  }

} // namespace mpdplayer
