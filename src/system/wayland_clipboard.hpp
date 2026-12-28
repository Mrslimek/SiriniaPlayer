#pragma once

#include "core/text_clipboard.h"

#include <ext-data-control-v1-client-protocol.h>
#include <wayland-client-protocol.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <poll.h>
#include <string>
#include <vector>

class WaylandConnection;

namespace mpdplayer {

  // Wayland clipboard transport behind lib's TextClipboard interface
  // (Input Ctrl+V/C/X + SelectableLabel copy). The library owns no
  // Wayland transport, so the application supplies this provider:
  // reads go through data_offer.receive() into a pipe drained
  // asynchronously from the poll loop (addPollFds/dispatchReady,
  // completing on the UI thread); writes become the selection owner
  // and serve bytes from the source send event.
  //
  // Transports: ext_data_control (wlr-data-control successor) is
  // preferred when advertised — some compositors (KWin) deliver
  // clipboard selections only there and never fire core
  // wl_data_device selection events; core wl_data_device is the
  // fallback.
  class WaylandClipboard final : public TextClipboard {
  public:
    explicit WaylandClipboard(WaylandConnection& connection);
    ~WaylandClipboard() override;

    WaylandClipboard(const WaylandClipboard&) = delete;
    WaylandClipboard& operator=(const WaylandClipboard&) = delete;

    // Cached text of the current selection; empty until a read for
    // the current offer has completed.
    [[nodiscard]] std::optional<std::string> clipboardText() override;
    void setClipboardText(std::string text) override;
    void requestClipboardText(std::function<void(std::optional<std::string>)> callback) override;

    void addPollFds(std::vector<pollfd>& fds) const;
    void dispatchReady(const std::vector<pollfd>& fds, std::size_t startIndex);

  private:
    static void handleGlobal(void* data, wl_registry* registry, std::uint32_t name, const char* interface,
                             std::uint32_t version);
    static void handleGlobalRemove(void* data, wl_registry* registry, std::uint32_t name);
    static void handleSelection(void* data, wl_data_device* device, wl_data_offer* offer);
    static void handleDataOffer(void* data, wl_data_device* device, wl_data_offer* offer);
    static void handleEnter(void* data, wl_data_device* device, std::uint32_t serial, wl_surface* surface,
                            wl_fixed_t x, wl_fixed_t y, wl_data_offer* offer);
    static void handleLeave(void* data, wl_data_device* device);
    static void handleMotion(void* data, wl_data_device* device, std::uint32_t time, wl_fixed_t x, wl_fixed_t y);
    static void handleDrop(void* data, wl_data_device* device);
    static void handleOffer(void* data, wl_data_offer* offer, const char* mimeType);
    static void handleSourceActions(void* data, wl_data_offer* offer, std::uint32_t actions);
    static void handleTarget(void* data, wl_data_source* source, const char* mimeType);
    static void handleSend(void* data, wl_data_source* source, const char* mimeType, std::int32_t fd);
    static void handleCancelled(void* data, wl_data_source* source);
    static void handleDndDropPerformed(void* data, wl_data_source* source);
    static void handleDndFinished(void* data, wl_data_source* source);
    static void handleExtDataOffer(void* data, ext_data_control_device_v1* device, ext_data_control_offer_v1* offer);
    static void handleExtSelection(void* data, ext_data_control_device_v1* device,
                                   ext_data_control_offer_v1* offer);
    static void handleExtFinished(void* data, ext_data_control_device_v1* device);
    static void handleExtPrimarySelection(void* data, ext_data_control_device_v1* device,
                                          ext_data_control_offer_v1* offer);
    static void handleExtOffer(void* data, ext_data_control_offer_v1* offer, const char* mimeType);
    static void handleExtSend(void* data, ext_data_control_source_v1* source, const char* mimeType,
                              std::int32_t fd);
    static void handleExtCancelled(void* data, ext_data_control_source_v1* source);

    void completePending(std::optional<std::string> text);
    void cancelRead();
    // True when the current offer (either transport) is usable.
    [[nodiscard]] bool hasOffer() const;
    [[nodiscard]] const std::vector<std::string>& currentMimes() const;

    static const wl_registry_listener kRegistryListener;
    static const wl_data_device_listener kDeviceListener;
    static const wl_data_offer_listener kOfferListener;
    static const wl_data_source_listener kSourceListener;
    static const ext_data_control_device_v1_listener kExtDeviceListener;
    static const ext_data_control_offer_v1_listener kExtOfferListener;
    static const ext_data_control_source_v1_listener kExtSourceListener;

    WaylandConnection& m_connection;
    wl_registry* m_registry = nullptr;
    std::uint32_t m_coreGlobalName = 0;
    std::uint32_t m_coreGlobalVersion = 0;
    std::uint32_t m_extGlobalName = 0;
    std::uint32_t m_extGlobalVersion = 0;
    bool m_useExt = false;
    wl_data_device_manager* m_manager = nullptr;
    wl_data_device* m_device = nullptr;
    ext_data_control_manager_v1* m_extManager = nullptr;
    ext_data_control_device_v1* m_extDevice = nullptr;
    ext_data_control_offer_v1* m_extOffer = nullptr;
    ext_data_control_offer_v1* m_extPendingOffer = nullptr;
    ext_data_control_source_v1* m_extSource = nullptr;
    wl_data_offer* m_offer = nullptr;
    std::vector<std::string> m_offerMimes;
    // Offer introduced by data_offer but not yet adopted (the
    // selection event, if any, follows for clipboard offers; drag
    // offers arrive here too and are dropped at enter).
    wl_data_offer* m_pendingOffer = nullptr;
    std::vector<std::string> m_pendingMimes;
    std::optional<std::string> m_cache;
    int m_readFd = -1;
    std::string m_readBuffer;
    std::uint64_t m_offerGeneration = 0;
    std::uint64_t m_readGeneration = 0;
    std::vector<std::function<void(std::optional<std::string>)>> m_pending;
    wl_data_source* m_source = nullptr;
    std::string m_ownText;
  };

} // namespace mpdplayer
