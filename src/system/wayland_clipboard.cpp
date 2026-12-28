#include "system/wayland_clipboard.hpp"

#include "core/log.h"
#include "wayland/wayland_connection.h"

#include <wayland-client.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <utility>

namespace mpdplayer {

  namespace {

    constexpr Logger kLog("clipboard");
    constexpr std::array<const char*, 3> kTextMimes = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain"};

    void writeClipboardText(std::int32_t fd, const std::string& text) {
      const char* begin = text.data();
      std::size_t remaining = text.size();
      while (remaining > 0) {
        const ssize_t written = ::write(fd, begin, remaining);
        if (written < 0) {
          if (errno == EINTR) {
            continue;
          }
          break;
        }
        begin += written;
        remaining -= static_cast<std::size_t>(written);
      }
      ::close(fd);
    }

  } // namespace

  const wl_registry_listener WaylandClipboard::kRegistryListener = {
      .global = handleGlobal,
      .global_remove = handleGlobalRemove,
  };
  const wl_data_device_listener WaylandClipboard::kDeviceListener = {
      .data_offer = handleDataOffer,
      .enter = handleEnter,
      .leave = handleLeave,
      .motion = handleMotion,
      .drop = handleDrop,
      .selection = handleSelection,
  };
  const wl_data_offer_listener WaylandClipboard::kOfferListener = {
      .offer = handleOffer,
      .source_actions = handleSourceActions,
  };
  const wl_data_source_listener WaylandClipboard::kSourceListener = {
      .target = handleTarget,
      .send = handleSend,
      .cancelled = handleCancelled,
      .dnd_drop_performed = handleDndDropPerformed,
      .dnd_finished = handleDndFinished,
  };
  const ext_data_control_device_v1_listener WaylandClipboard::kExtDeviceListener = {
      .data_offer = handleExtDataOffer,
      .selection = handleExtSelection,
      .finished = handleExtFinished,
      .primary_selection = handleExtPrimarySelection,
  };
  const ext_data_control_offer_v1_listener WaylandClipboard::kExtOfferListener = {
      .offer = handleExtOffer,
  };
  const ext_data_control_source_v1_listener WaylandClipboard::kExtSourceListener = {
      .send = handleExtSend,
      .cancelled = handleExtCancelled,
  };

  WaylandClipboard::WaylandClipboard(WaylandConnection& connection) : m_connection(connection) {
    wl_display* display = m_connection.display();
    if (display == nullptr) {
      return;
    }
    m_registry = wl_display_get_registry(display);
    if (m_registry == nullptr) {
      return;
    }
    wl_registry_add_listener(m_registry, &kRegistryListener, this);
    wl_display_roundtrip(display);
    // Bind after the roundtrip: prefer ext-data-control (some
    // compositors deliver clipboard selections only there), fall
    // back to core wl_data_device.
    wl_seat* seat = m_connection.seat();
    if (m_extGlobalName != 0 && seat != nullptr) {
      m_extManager = static_cast<ext_data_control_manager_v1*>(wl_registry_bind(
          m_registry, m_extGlobalName, &ext_data_control_manager_v1_interface, std::min(m_extGlobalVersion, 1u)));
      if (m_extManager != nullptr) {
        m_extDevice = ext_data_control_manager_v1_get_data_device(m_extManager, seat);
      }
      if (m_extDevice != nullptr) {
        ext_data_control_device_v1_add_listener(m_extDevice, &kExtDeviceListener, this);
        m_useExt = true;
      } else if (m_extManager != nullptr) {
        ext_data_control_manager_v1_destroy(m_extManager);
        m_extManager = nullptr;
      }
    }
    if (!m_useExt && m_coreGlobalName != 0 && seat != nullptr) {
      m_manager = static_cast<wl_data_device_manager*>(wl_registry_bind(
          m_registry, m_coreGlobalName, &wl_data_device_manager_interface, std::min(m_coreGlobalVersion, 3u)));
      if (m_manager != nullptr) {
        m_device = wl_data_device_manager_get_data_device(m_manager, seat);
      }
      if (m_device != nullptr) {
        wl_data_device_add_listener(m_device, &kDeviceListener, this);
      }
    }
    if (m_useExt || m_device != nullptr) {
      wl_display_flush(display);
    }
    kLog.info("clipboard provider ready: transport={}", m_useExt ? "ext-data-control" : (m_device != nullptr ? "core" : "none"));
    if (!m_useExt && m_manager == nullptr) {
      kLog.warn("compositor offers no data-control globals; clipboard is disabled");
      wl_registry_destroy(m_registry);
      m_registry = nullptr;
    }
  }

  WaylandClipboard::~WaylandClipboard() {
    cancelRead();
    if (m_pendingOffer != nullptr && m_pendingOffer != m_offer) {
      wl_data_offer_destroy(m_pendingOffer);
    }
    if (m_offer != nullptr) {
      wl_data_offer_destroy(m_offer);
    }
    if (m_source != nullptr) {
      wl_data_source_destroy(m_source);
    }
    if (m_device != nullptr) {
      wl_data_device_destroy(m_device);
    }
    if (m_manager != nullptr) {
      wl_data_device_manager_destroy(m_manager);
    }
    if (m_extPendingOffer != nullptr && m_extPendingOffer != m_extOffer) {
      ext_data_control_offer_v1_destroy(m_extPendingOffer);
    }
    if (m_extOffer != nullptr) {
      ext_data_control_offer_v1_destroy(m_extOffer);
    }
    if (m_extSource != nullptr) {
      ext_data_control_source_v1_destroy(m_extSource);
    }
    if (m_extDevice != nullptr) {
      ext_data_control_device_v1_destroy(m_extDevice);
    }
    if (m_extManager != nullptr) {
      ext_data_control_manager_v1_destroy(m_extManager);
    }
    if (m_registry != nullptr) {
      wl_registry_destroy(m_registry);
    }
  }

  std::optional<std::string> WaylandClipboard::clipboardText() { return m_cache; }

  void WaylandClipboard::setClipboardText(std::string text) {
    m_ownText = std::move(text);
    kLog.info("copy: becoming selection owner ({} bytes, serial {})", m_ownText.size(),
              m_connection.lastInputSerial());
    if (m_useExt) {
      if (m_extDevice == nullptr || m_extManager == nullptr) {
        return;
      }
      if (m_extSource != nullptr) {
        ext_data_control_source_v1_destroy(m_extSource);
        m_extSource = nullptr;
      }
      m_extSource = ext_data_control_manager_v1_create_data_source(m_extManager);
      if (m_extSource == nullptr) {
        return;
      }
      ext_data_control_source_v1_add_listener(m_extSource, &kExtSourceListener, this);
      for (const char* mime : kTextMimes) {
        ext_data_control_source_v1_offer(m_extSource, mime);
      }
      // ext-data-control set_selection takes no serial (unlike core).
      ext_data_control_device_v1_set_selection(m_extDevice, m_extSource);
    } else {
      if (m_device == nullptr || m_manager == nullptr) {
        return;
      }
      if (m_source != nullptr) {
        wl_data_source_destroy(m_source);
        m_source = nullptr;
      }
      m_source = wl_data_device_manager_create_data_source(m_manager);
      if (m_source == nullptr) {
        return;
      }
      wl_data_source_add_listener(m_source, &kSourceListener, this);
      for (const char* mime : kTextMimes) {
        wl_data_source_offer(m_source, mime);
      }
      wl_data_device_set_selection(m_device, m_source, m_connection.lastInputSerial());
    }
    if (wl_display* display = m_connection.display(); display != nullptr) {
      wl_display_flush(display);
    }
  }

  bool WaylandClipboard::hasOffer() const { return m_useExt ? m_extOffer != nullptr : m_offer != nullptr; }

  const std::vector<std::string>& WaylandClipboard::currentMimes() const { return m_offerMimes; }

  void WaylandClipboard::requestClipboardText(std::function<void(std::optional<std::string>)> callback) {
    if (m_cache.has_value() && hasOffer()) {
      kLog.info("paste: serving cached {} bytes", m_cache->size());
      callback(m_cache);
      return;
    }
    if (!hasOffer() || (m_useExt ? m_extManager == nullptr : m_manager == nullptr)) {
      kLog.warn("paste requested but no clipboard offer (transport={} offer={})", m_useExt ? "ext" : "core",
                hasOffer());
      callback(std::nullopt);
      return;
    }
    const char* mime = nullptr;
    for (const char* preferred : kTextMimes) {
      if (std::find(currentMimes().begin(), currentMimes().end(), preferred) != currentMimes().end()) {
        mime = preferred;
        break;
      }
    }
    if (mime == nullptr) {
      std::string offered;
      for (const std::string& offeredMime : currentMimes()) {
        if (!offered.empty()) {
          offered += ", ";
        }
        offered += offeredMime;
      }
      kLog.warn("paste requested but no text mime offered ({} types: {})", currentMimes().size(), offered);
      callback(std::nullopt);
      return;
    }
    kLog.info("paste: receiving mime={}", mime);
    m_pending.push_back(std::move(callback));
    if (m_readFd >= 0) {
      return; // a read for this offer is already in flight
    }
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) {
      completePending(std::nullopt);
      return;
    }
    if (m_useExt) {
      ext_data_control_offer_v1_receive(m_extOffer, mime, fds[1]);
    } else {
      wl_data_offer_receive(m_offer, mime, fds[1]);
    }
    ::close(fds[1]);
    if (const int flags = ::fcntl(fds[0], F_GETFL, 0); flags >= 0) {
      ::fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
    }
    m_readFd = fds[0];
    m_readBuffer.clear();
    m_readGeneration = m_offerGeneration;
    if (wl_display* display = m_connection.display(); display != nullptr) {
      wl_display_flush(display);
    }
  }

  void WaylandClipboard::addPollFds(std::vector<pollfd>& fds) const {
    if (m_readFd >= 0) {
      fds.push_back(pollfd{.fd = m_readFd, .events = POLLIN, .revents = 0});
    }
  }

  void WaylandClipboard::dispatchReady(const std::vector<pollfd>& fds, std::size_t startIndex) {
    if (m_readFd < 0) {
      return;
    }
    bool ready = false;
    for (std::size_t i = startIndex; i < fds.size(); ++i) {
      if (fds[i].fd == m_readFd && fds[i].revents != 0) {
        ready = true;
      }
    }
    if (!ready) {
      return;
    }
    bool eof = false;
    bool readError = false;
    std::array<char, 4096> chunk;
    while (true) {
      const ssize_t count = ::read(m_readFd, chunk.data(), chunk.size());
      if (count > 0) {
        m_readBuffer.append(chunk.data(), static_cast<std::size_t>(count));
        continue;
      }
      if (count == 0) {
        eof = true;
        break;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      }
      readError = true;
      eof = true;
      break;
    }
    if (!eof) {
      return; // source still writing; the next poll wakes us again
    }
    ::close(m_readFd);
    m_readFd = -1;
    if (readError || m_readGeneration != m_offerGeneration) {
      kLog.warn("paste: read failed (error={} superseded={})", readError,
                m_readGeneration != m_offerGeneration);
      m_readBuffer.clear();
      completePending(std::nullopt);
      return;
    }
    if (!m_readBuffer.empty() && m_readBuffer.back() == '\0') {
      m_readBuffer.pop_back();
    }
    kLog.info("paste: read {} bytes", m_readBuffer.size());
    m_cache = m_readBuffer;
    m_readBuffer.clear();
    completePending(m_cache);
  }

  void WaylandClipboard::completePending(std::optional<std::string> text) {
    std::vector<std::function<void(std::optional<std::string>)>> pending = std::move(m_pending);
    m_pending.clear();
    for (auto& callback : pending) {
      callback(text);
    }
  }

  void WaylandClipboard::cancelRead() {
    if (m_readFd >= 0) {
      ::close(m_readFd);
      m_readFd = -1;
      m_readBuffer.clear();
    }
    if (!m_pending.empty()) {
      completePending(std::nullopt);
    }
  }

  void WaylandClipboard::handleGlobal(void* data, wl_registry*, std::uint32_t name, const char* interface,
                                       std::uint32_t version) {
    // Record only; binding happens in the constructor after the
    // roundtrip so the transport choice sees every global.
    auto* self = static_cast<WaylandClipboard*>(data);
    if (std::strcmp(interface, wl_data_device_manager_interface.name) == 0) {
      self->m_coreGlobalName = name;
      self->m_coreGlobalVersion = version;
    } else if (std::strcmp(interface, ext_data_control_manager_v1_interface.name) == 0) {
      kLog.info("found ext_data_control_manager_v1 v{}", version);
      self->m_extGlobalName = name;
      self->m_extGlobalVersion = version;
    }
  }

  void WaylandClipboard::handleGlobalRemove(void*, wl_registry*, std::uint32_t) {}

  void WaylandClipboard::handleSelection(void* data, wl_data_device*, wl_data_offer* offer) {
    auto* self = static_cast<WaylandClipboard*>(data);
    kLog.info("selection changed: offer={}", offer != nullptr);
    // The previous offer is gone: fail any read still targeting it.
    self->cancelRead();
    self->m_cache.reset();
    ++self->m_offerGeneration;
    if (offer == nullptr) {
      if (self->m_offer != nullptr) {
        wl_data_offer_destroy(self->m_offer);
        self->m_offer = nullptr;
      }
      self->m_offerMimes.clear();
      return;
    }
    if (self->m_pendingOffer == offer) {
      // Adopt the pending offer with the mime types it announced.
      self->m_offerMimes = std::move(self->m_pendingMimes);
      self->m_pendingMimes.clear();
      self->m_pendingOffer = nullptr;
    } else {
      wl_data_offer_add_listener(offer, &kOfferListener, self);
      self->m_offerMimes.clear();
    }
    if (self->m_offer != nullptr && self->m_offer != offer) {
      wl_data_offer_destroy(self->m_offer);
    }
    self->m_offer = offer;
  }

  void WaylandClipboard::handleDataOffer(void* data, wl_data_device*, wl_data_offer* offer) {
    kLog.info("data_offer (core)");
    // Every offer (selection or drag) is introduced here first; the
    // selection/enter event that adopts it follows. Destroying it
    // here would make the compositor's selection event target a dead
    // proxy (libwayland drops it). Track it as pending instead.
    auto* self = static_cast<WaylandClipboard*>(data);
    if (self->m_pendingOffer != nullptr && self->m_pendingOffer != self->m_offer) {
      wl_data_offer_destroy(self->m_pendingOffer);
    }
    self->m_pendingOffer = offer;
    self->m_pendingMimes.clear();
    wl_data_offer_add_listener(offer, &kOfferListener, self);
  }

  void WaylandClipboard::handleEnter(void* data, wl_data_device*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t,
                                     wl_data_offer* offer) {
    // Drag-and-drop into Sirinia is not supported; destroying the
    // drag offer cancels the drag.
    auto* self = static_cast<WaylandClipboard*>(data);
    if (offer == self->m_pendingOffer) {
      self->m_pendingOffer = nullptr;
      self->m_pendingMimes.clear();
    }
    wl_data_offer_destroy(offer);
  }
  void WaylandClipboard::handleLeave(void*, wl_data_device*) {}
  void WaylandClipboard::handleMotion(void*, wl_data_device*, std::uint32_t, wl_fixed_t, wl_fixed_t) {}
  void WaylandClipboard::handleDrop(void*, wl_data_device*) {}

  void WaylandClipboard::handleOffer(void* data, wl_data_offer* offer, const char* mimeType) {
    auto* self = static_cast<WaylandClipboard*>(data);
    if (offer == self->m_pendingOffer) {
      self->m_pendingMimes.emplace_back(mimeType);
    } else if (offer == self->m_offer) {
      self->m_offerMimes.emplace_back(mimeType);
    }
  }

  void WaylandClipboard::handleSourceActions(void*, wl_data_offer*, std::uint32_t) {}

  void WaylandClipboard::handleTarget(void*, wl_data_source*, const char*) {}

  void WaylandClipboard::handleSend(void* data, wl_data_source*, const char*, std::int32_t fd) {
    auto* self = static_cast<WaylandClipboard*>(data);
    writeClipboardText(fd, self->m_ownText);
  }

  void WaylandClipboard::handleCancelled(void* data, wl_data_source* source) {
    auto* self = static_cast<WaylandClipboard*>(data);
    if (source == self->m_source) {
      wl_data_source_destroy(source);
      self->m_source = nullptr;
    }
  }

  void WaylandClipboard::handleDndDropPerformed(void*, wl_data_source*) {}

  void WaylandClipboard::handleDndFinished(void* data, wl_data_source* source) {
    auto* self = static_cast<WaylandClipboard*>(data);
    if (source == self->m_source) {
      wl_data_source_destroy(source);
      self->m_source = nullptr;
    }
  }

  void WaylandClipboard::handleExtDataOffer(void* data, ext_data_control_device_v1*,
                                            ext_data_control_offer_v1* offer) {
    // Same adoption pattern as core: selection follows data_offer.
    auto* self = static_cast<WaylandClipboard*>(data);
    kLog.info("data_offer (ext)");
    if (self->m_extPendingOffer != nullptr && self->m_extPendingOffer != self->m_extOffer) {
      ext_data_control_offer_v1_destroy(self->m_extPendingOffer);
    }
    self->m_extPendingOffer = offer;
    self->m_pendingMimes.clear();
    ext_data_control_offer_v1_add_listener(offer, &kExtOfferListener, self);
  }

  void WaylandClipboard::handleExtSelection(void* data, ext_data_control_device_v1*,
                                            ext_data_control_offer_v1* offer) {
    auto* self = static_cast<WaylandClipboard*>(data);
    kLog.info("selection changed (ext): offer={}", offer != nullptr);
    self->cancelRead();
    self->m_cache.reset();
    ++self->m_offerGeneration;
    if (offer == nullptr) {
      if (self->m_extOffer != nullptr) {
        ext_data_control_offer_v1_destroy(self->m_extOffer);
        self->m_extOffer = nullptr;
      }
      self->m_offerMimes.clear();
      return;
    }
    if (self->m_extPendingOffer == offer) {
      self->m_offerMimes = std::move(self->m_pendingMimes);
      self->m_pendingMimes.clear();
      self->m_extPendingOffer = nullptr;
    } else {
      ext_data_control_offer_v1_add_listener(offer, &kExtOfferListener, self);
      self->m_offerMimes.clear();
    }
    if (self->m_extOffer != nullptr && self->m_extOffer != offer) {
      ext_data_control_offer_v1_destroy(self->m_extOffer);
    }
    self->m_extOffer = offer;
  }

  void WaylandClipboard::handleExtFinished(void* data, ext_data_control_device_v1* device) {
    auto* self = static_cast<WaylandClipboard*>(data);
    kLog.warn("ext device finished (compositor revoked the data device)");
    if (device != self->m_extDevice) {
      return;
    }
    self->cancelRead();
    if (self->m_extPendingOffer != nullptr) {
      ext_data_control_offer_v1_destroy(self->m_extPendingOffer);
      self->m_extPendingOffer = nullptr;
    }
    if (self->m_extOffer != nullptr) {
      ext_data_control_offer_v1_destroy(self->m_extOffer);
      self->m_extOffer = nullptr;
    }
    self->m_offerMimes.clear();
    self->m_pendingMimes.clear();
    ext_data_control_device_v1_destroy(device);
    self->m_extDevice = nullptr;
  }

  void WaylandClipboard::handleExtPrimarySelection(void* data, ext_data_control_device_v1*,
                                                   ext_data_control_offer_v1* offer) {
    // Primary selection paste is not supported; drop the offer view.
    // It arrives via data_offer first, so it may be our pending offer.
    auto* self = static_cast<WaylandClipboard*>(data);
    if (offer == self->m_extPendingOffer) {
      self->m_extPendingOffer = nullptr;
      self->m_pendingMimes.clear();
    }
    if (offer != nullptr) {
      ext_data_control_offer_v1_destroy(offer);
    }
  }

  void WaylandClipboard::handleExtOffer(void* data, ext_data_control_offer_v1* offer, const char* mimeType) {
    auto* self = static_cast<WaylandClipboard*>(data);
    if (offer == self->m_extPendingOffer) {
      self->m_pendingMimes.emplace_back(mimeType);
    } else if (offer == self->m_extOffer) {
      self->m_offerMimes.emplace_back(mimeType);
    }
  }

  void WaylandClipboard::handleExtSend(void* data, ext_data_control_source_v1*, const char*, std::int32_t fd) {
    auto* self = static_cast<WaylandClipboard*>(data);
    writeClipboardText(fd, self->m_ownText);
  }

  void WaylandClipboard::handleExtCancelled(void* data, ext_data_control_source_v1* source) {
    auto* self = static_cast<WaylandClipboard*>(data);
    if (source == self->m_extSource) {
      ext_data_control_source_v1_destroy(source);
      self->m_extSource = nullptr;
    }
  }

} // namespace mpdplayer
