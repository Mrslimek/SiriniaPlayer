#pragma once

#include "wayland/toplevel_surface.h"

#include <functional>
#include <memory>

namespace mpdplayer {

  // Toplevel that asks the compositor for server-side decorations and
  // reports whether it got them (modeled on Luciole's WindowSurface):
  // when the compositor honors SSD, the app hides its own window
  // controls; when it forces client-side decorations (e.g.
  // GNOME/mutter), the app shows them. setUseSSD(false) forces
  // client-side mode (own controls even where SSD is available).
  class SiriniaWindowSurface final : public ToplevelSurface {
  public:
    explicit SiriniaWindowSurface(WaylandConnection& connection);
    ~SiriniaWindowSurface() override;
    SiriniaWindowSurface(const SiriniaWindowSurface&) = delete;
    SiriniaWindowSurface& operator=(const SiriniaWindowSurface&) = delete;

    [[nodiscard]] bool serverDecorated() const;
    [[nodiscard]] bool supportsSSD() const;
    void setUseSSD(bool enabled);
    // Fired when the compositor's granted decoration mode changes;
    // titlebar visibility is a build-time decision, so owners must
    // rebuild (not just relayout) from this.
    void setDecorationChangedCallback(std::function<void()> callback);

  private:
    struct Decoration;
    std::shared_ptr<Decoration> m_decoration;
  };

} // namespace mpdplayer
