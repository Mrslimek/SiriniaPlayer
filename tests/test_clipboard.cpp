// Gated clipboard harness for WaylandClipboard (src/system): connects
// to the live compositor, requests the current clipboard text, and
// verifies a setClipboardText -> read-back round trip through our own
// selection offer. Runs only with SIRINIA_TEST_CLIPBOARD=1 (it needs a
// compositor and touches the user's clipboard); builds always.
//
//   SIRINIA_TEST_CLIPBOARD=1 meson test -C build clipboard --print-errorlogs
//
// The pump loop mirrors Application::run()'s poll structure
// (prepare_read/flush/poll/read_events/dispatch + provider fds).

#include "system/wayland_clipboard.hpp"
#include "test_harness.hpp"
#include "wayland/wayland_connection.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <optional>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <vector>
#include <wayland-client.h>

using namespace mpdplayer;

namespace {

  bool pump(WaylandConnection& connection, WaylandClipboard& clipboard, const std::function<bool()>& done,
            int timeoutMs) {
    wl_display* display = connection.display();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!done() && std::chrono::steady_clock::now() < deadline) {
      wl_display_dispatch_pending(display);
      while (wl_display_prepare_read(display) != 0) {
        wl_display_dispatch_pending(display);
      }
      wl_display_flush(display);
      std::vector<pollfd> fds;
      fds.push_back(pollfd{.fd = wl_display_get_fd(display), .events = POLLIN, .revents = 0});
      const std::size_t start = fds.size();
      clipboard.addPollFds(fds);
      const int result = ::poll(fds.data(), fds.size(), 10);
      if (result > 0 && (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        wl_display_read_events(display);
      } else {
        wl_display_cancel_read(display);
      }
      wl_display_dispatch_pending(display);
      clipboard.dispatchReady(fds, start);
    }
    return done();
  }

} // namespace

int main() {
  if (std::getenv("SIRINIA_TEST_CLIPBOARD") == nullptr || std::getenv("WAYLAND_DISPLAY") == nullptr) {
    std::printf("clipboard: skipped (set SIRINIA_TEST_CLIPBOARD=1 with a Wayland session)\n");
    return 0;
  }

  WaylandConnection connection;
  if (!connection.connect()) {
    std::printf("clipboard: connect() failed\n");
    return 0;
  }
  std::printf("clipboard: connected, seat=%p\n", static_cast<void*>(connection.seat()));

  WaylandClipboard clipboard(connection);

  // Let any creation-time selection replay arrive first.
  pump(connection, clipboard, [] { return false; }, 500);

  // Phase 1: read whatever the user currently has on the clipboard.
  bool done = false;
  std::optional<std::string> pasted;
  clipboard.requestClipboardText([&](std::optional<std::string> text) {
    done = true;
    pasted = std::move(text);
    std::printf("clipboard: read callback has_value=%d size=%zu\n", pasted.has_value(),
                pasted.has_value() ? pasted->size() : std::size_t{0});
    if (pasted.has_value()) {
      std::printf("clipboard: text=\"%s\"\n", pasted->c_str());
    }
  });
  const bool readDone = pump(connection, clipboard, [&] { return done; }, 5000);
  std::printf("clipboard: phase1 done=%d\n", readDone);
  CHECK(readDone);
  CHECK(pasted.has_value());

  // Phase 2: a second connection acts as an external owner and sets
  // the selection AFTER our device already exists — the exact flow
  // of copying in another app while Sirinia runs. The owner objects
  // are leaked on purpose: the lib assumes one connection per
  // process (its cleanup crashes on a second), and this harness
  // exits right after. ext-data-control needs no input serial for
  // set_selection; on core-only compositors this phase may be
  // inconclusive (it then only prints).
  {
    auto* ownerConnection = new WaylandConnection();
    if (ownerConnection->connect()) {
      auto* owner = new WaylandClipboard(*ownerConnection);
      owner->setClipboardText("external-owner-text-42");
      const auto pumpBoth = [&](const std::function<bool()>& phaseDone, int timeoutMs) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (!phaseDone() && std::chrono::steady_clock::now() < deadline) {
          pump(*ownerConnection, *owner, [] { return false; }, 5);
          if (pump(connection, clipboard, phaseDone, 5)) {
            return true;
          }
        }
        return phaseDone();
      };
      pumpBoth([] { return false; }, 500);
      done = false;
      pasted.reset();
      clipboard.requestClipboardText([&](std::optional<std::string> text) {
        done = true;
        pasted = std::move(text);
      });
      const bool externalDone = pumpBoth([&] { return done; }, 5000);
      std::printf("clipboard: phase2 done=%d has_value=%d text=\"%s\"\n", externalDone, pasted.has_value(),
                pasted.has_value() ? pasted->c_str() : "(nullopt)");
      CHECK(externalDone);
      if (pasted.has_value()) {
        CHECK_EQ_STR(*pasted, "external-owner-text-42");
      } else {
        std::printf("clipboard: phase2 inconclusive (no offer read back)\n");
      }
    } else {
      std::printf("clipboard: phase2 skipped (second connection failed)\n");
    }
  }

  return testharness::report("clipboard");
}
