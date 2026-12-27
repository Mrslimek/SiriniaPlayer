#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <poll.h>
#include <string>
#include <sys/types.h>
#include <vector>

namespace mpdplayer {

  // Local stream playback engine: spawns `mpv` as a subprocess to
  // play an MPD server's HTTP stream (httpd/shout output) on this
  // machine while Sirinia keeps controlling playback through MPD —
  // the desktop equivalent of PixelPlayer's control+listen flow.
  // IPC over a Unix socket (mpv --input-ipc-server) for volume/quit;
  // the poll loop drives connection retries and reply draining via
  // addPollFds/dispatchReady/tick, mirroring the clipboard provider.
  // If mpv is missing or exits, the player latches unavailable for
  // the session instead of respawning in a loop.
  class LocalStreamPlayer {
  public:
    LocalStreamPlayer();
    ~LocalStreamPlayer();

    LocalStreamPlayer(const LocalStreamPlayer&) = delete;
    LocalStreamPlayer& operator=(const LocalStreamPlayer&) = delete;

    [[nodiscard]] bool running() const { return m_pid > 0; }
    [[nodiscard]] bool unavailable() const { return m_unavailable; }

    // Start playing `url` at `volume` (0-100). No-op when already
    // running the same URL (volume is still synced).
    void start(const std::string& url, int volume);
    void stop();
    void setVolume(int volume);

    void addPollFds(std::vector<pollfd>& fds) const;
    void dispatchReady(const std::vector<pollfd>& fds, std::size_t startIndex);
    // Cheap per-loop housekeeping: reap the child, retry IPC connect.
    void tick();

  private:
    bool sendCommand(const std::string& jsonLine);
    void connectIpc();
    void finishConnect();
    void onConnected();
    void reapChild();
    void drainExecError();
    void closeFds();
    void checkStreamLoaded();
    void handleIpcLine(const std::string& line);
    void loadStream();

    pid_t m_pid = -1;
    int m_ipcFd = -1;
    int m_execErrFd = -1;
    bool m_connecting = false;
    bool m_unavailable = false;
    std::string m_url;
    std::string m_socketPath;
    int m_volume = -1;
    // Load-failure recovery: mpv stays idle (silently) when the
    // initial loadfile misses (e.g. raced the httpd encoder bind).
    // Periodically ask for `filename`; unavailable → reload.
    std::string m_ipcBuffer;
    bool m_awaitingFilename = false;
    std::chrono::steady_clock::time_point m_lastFilenameCheck{};
  };

} // namespace mpdplayer
