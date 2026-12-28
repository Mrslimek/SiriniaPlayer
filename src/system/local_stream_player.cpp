#include "system/local_stream_player.hpp"

#include "core/log.h"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

namespace mpdplayer {

  namespace {

    constexpr Logger kLog("stream-player");

    void closeFd(int& fd) {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }

  } // namespace

  LocalStreamPlayer::LocalStreamPlayer() {
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    const std::string dir = (runtime != nullptr && runtime[0] != '\0') ? runtime : "/tmp";
    m_socketPath = dir + "/sirinia-mpv.sock";
  }

  LocalStreamPlayer::~LocalStreamPlayer() { stop(); }

  void LocalStreamPlayer::start(const std::string& url, int volume) {
    if (m_unavailable) {
      return;
    }
    const int clamped = std::clamp(volume, 0, 100);
    if (m_pid > 0 && m_url == url) {
      // Already playing this stream: leave mpv's volume alone (the
      // user controls it via the system mixer / MPRIS).
      return;
    }
    if (m_pid > 0) {
      stop();
    }
    ::unlink(m_socketPath.c_str());
    if (m_socketPath.size() >= sizeof(sockaddr_un::sun_path)) {
      kLog.warn("mpv IPC socket path too long");
      m_unavailable = true;
      return;
    }
    int errFds[2] = {-1, -1};
    if (::pipe2(errFds, O_CLOEXEC) != 0) {
      kLog.warn("pipe2 failed for mpv exec-error reporting");
      m_unavailable = true;
      return;
    }
    const std::string ipcArg = "--input-ipc-server=" + m_socketPath;
    const std::string volumeArg = "--volume=" + std::to_string(clamped);
    const pid_t pid = ::fork();
    if (pid < 0) {
      kLog.warn("fork for mpv failed");
      ::close(errFds[0]);
      ::close(errFds[1]);
      m_unavailable = true;
      return;
    }
    if (pid == 0) {
      // Child: detached session, silent stdio, exec mpv.
      // Die with the app no matter how it exits (clean, crash, SIGKILL):
      // an orphaned mpv would keep playing the stream invisibly.
      ::prctl(PR_SET_PDEATHSIG, SIGKILL);
      if (::getppid() == 1) {
        _exit(127);
      }
      ::setsid();
      const int devnull = ::open("/dev/null", O_RDWR);
      if (devnull >= 0) {
        ::dup2(devnull, STDIN_FILENO);
        ::dup2(devnull, STDOUT_FILENO);
        ::dup2(devnull, STDERR_FILENO);
      }
      ::close(errFds[0]);
      ::execlp("mpv", "mpv", "--no-video", "--idle=yes", "--no-terminal", "--really-quiet", ipcArg.c_str(),
               volumeArg.c_str(), url.c_str(), nullptr);
      const int savedErrno = errno;
      const ssize_t ignored = ::write(errFds[1], &savedErrno, sizeof(savedErrno));
      (void)ignored;
      _exit(127);
    }
    ::close(errFds[1]);
    if (const int flags = ::fcntl(errFds[0], F_GETFL, 0); flags >= 0) {
      ::fcntl(errFds[0], F_SETFL, flags | O_NONBLOCK);
    }
    m_pid = pid;
    m_execErrFd = errFds[0];
    m_url = url;
    m_volume = clamped;
    m_awaitingFilename = false;
    m_lastFilenameCheck = std::chrono::steady_clock::now();
    kLog.info("local stream playback: mpv started for {}", url);
    tick();
  }

  void LocalStreamPlayer::stop() {
    if (m_ipcFd >= 0 && !m_connecting) {
      sendCommand("{\"command\":[\"quit\"]}");
    }
    closeFds();
    if (m_pid > 0) {
      ::kill(m_pid, SIGTERM);
      bool reaped = false;
      for (int i = 0; i < 30 && !reaped; ++i) {
        const pid_t waited = ::waitpid(m_pid, nullptr, WNOHANG);
        reaped = waited == m_pid || waited < 0;
        if (!reaped) {
          ::usleep(10 * 1000);
        }
      }
      if (!reaped) {
        ::kill(m_pid, SIGKILL);
        ::waitpid(m_pid, nullptr, 0);
      }
      m_pid = -1;
    }
    m_url.clear();
    m_volume = -1;
  }

  void LocalStreamPlayer::setVolume(int volume) {
    const int clamped = std::clamp(volume, 0, 100);
    if (clamped == m_volume) {
      return;
    }
    m_volume = clamped;
    if (m_ipcFd >= 0 && !m_connecting) {
      sendCommand("{\"command\":[\"set_property\",\"volume\"," + std::to_string(clamped) + "]}");
    }
  }

  bool LocalStreamPlayer::sendCommand(const std::string& jsonLine) {
    if (m_ipcFd < 0 || m_connecting) {
      return false;
    }
    const std::string line = jsonLine + "\n";
    const char* begin = line.data();
    std::size_t remaining = line.size();
    while (remaining > 0) {
      const ssize_t written = ::write(m_ipcFd, begin, remaining);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      begin += written;
      remaining -= static_cast<std::size_t>(written);
    }
    return true;
  }

  void LocalStreamPlayer::connectIpc() {
    if (m_ipcFd >= 0 || m_pid <= 0 || m_unavailable) {
      return;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
      return;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, m_socketPath.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      if (errno == EINPROGRESS) {
        m_ipcFd = fd;
        m_connecting = true;
        return;
      }
      ::close(fd);
      return;
    }
    m_ipcFd = fd;
    m_connecting = false;
    onConnected();
  }

  void LocalStreamPlayer::finishConnect() {
    int error = 0;
    socklen_t len = sizeof(error);
    if (::getsockopt(m_ipcFd, SOL_SOCKET, SO_ERROR, &error, &len) != 0 || error != 0) {
      closeFds();
      return;
    }
    m_connecting = false;
    onConnected();
  }

  void LocalStreamPlayer::onConnected() {
    if (m_volume >= 0) {
      sendCommand("{\"command\":[\"set_property\",\"volume\"," + std::to_string(m_volume) + "]}");
    }
  }

  void LocalStreamPlayer::tick() {
    reapChild();
    drainExecError();
    if (m_pid > 0 && m_ipcFd < 0) {
      connectIpc();
    }
    checkStreamLoaded();
  }

  void LocalStreamPlayer::checkStreamLoaded() {
    if (m_ipcFd < 0 || m_connecting || m_awaitingFilename || m_url.empty()) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - m_lastFilenameCheck < std::chrono::seconds(1)) {
      return;
    }
    m_lastFilenameCheck = now;
    if (sendCommand("{\"command\":[\"get_property\",\"filename\"]}")) {
      m_awaitingFilename = true;
    }
  }

  void LocalStreamPlayer::handleIpcLine(const std::string& line) {
    if (!m_awaitingFilename) {
      return;
    }
    if (line.find("property unavailable") != std::string::npos) {
      m_awaitingFilename = false;
      kLog.warn("mpv stream not loaded (idle); requesting loadfile");
      loadStream();
    } else if (line.find("\"data\"") != std::string::npos) {
      m_awaitingFilename = false;
    }
  }

  void LocalStreamPlayer::loadStream() {
    std::string escaped;
    escaped.reserve(m_url.size());
    for (const char c : m_url) {
      if (c == '"' || c == '\\') {
        escaped += '\\';
      }
      escaped += c;
    }
    sendCommand("{\"command\":[\"loadfile\",\"" + escaped + "\",\"replace\"]}");
  }

  void LocalStreamPlayer::reapChild() {
    if (m_pid <= 0) {
      return;
    }
    const pid_t waited = ::waitpid(m_pid, nullptr, WNOHANG);
    if (waited == m_pid) {
      kLog.warn("mpv exited unexpectedly");
      m_pid = -1;
      closeFds();
      m_url.clear();
    }
  }

  void LocalStreamPlayer::drainExecError() {
    if (m_execErrFd < 0) {
      return;
    }
    int childErrno = 0;
    const ssize_t count = ::read(m_execErrFd, &childErrno, sizeof(childErrno));
    if (count > 0) {
      kLog.warn("mpv could not start (errno {}); local stream playback unavailable", childErrno);
      m_unavailable = true;
      closeFd(m_execErrFd);
      if (m_pid > 0) {
        ::kill(m_pid, SIGKILL);
        ::waitpid(m_pid, nullptr, 0);
        m_pid = -1;
      }
      closeFd(m_ipcFd);
      m_connecting = false;
      m_url.clear();
    } else if (count == 0) {
      closeFd(m_execErrFd); // write end closed: exec succeeded
    }
  }

  void LocalStreamPlayer::closeFds() {
    closeFd(m_ipcFd);
    closeFd(m_execErrFd);
    m_connecting = false;
    m_awaitingFilename = false;
    m_ipcBuffer.clear();
  }

  void LocalStreamPlayer::addPollFds(std::vector<pollfd>& fds) const {
    if (m_execErrFd >= 0) {
      fds.push_back(pollfd{.fd = m_execErrFd, .events = POLLIN, .revents = 0});
    }
    if (m_ipcFd >= 0) {
      fds.push_back(pollfd{.fd = m_ipcFd, .events = static_cast<short>(POLLIN | (m_connecting ? POLLOUT : 0)), .revents = 0});
    }
  }

  void LocalStreamPlayer::dispatchReady(const std::vector<pollfd>& fds, std::size_t startIndex) {
    for (std::size_t i = startIndex; i < fds.size(); ++i) {
      if (fds[i].revents == 0) {
        continue;
      }
      if (fds[i].fd == m_execErrFd) {
        drainExecError();
      } else if (fds[i].fd == m_ipcFd) {
        if (m_connecting && (fds[i].revents & POLLOUT) != 0) {
          finishConnect();
          continue;
        }
        if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
          // Drain replies, watching for the filename check result.
          std::array<char, 4096> chunk;
          while (true) {
            const ssize_t count = ::read(m_ipcFd, chunk.data(), chunk.size());
            if (count > 0) {
              m_ipcBuffer.append(chunk.data(), static_cast<std::size_t>(count));
              continue;
            }
            if (count < 0 && errno == EINTR) {
              continue;
            }
            break;
          }
          std::size_t newline = m_ipcBuffer.find('\n');
          while (newline != std::string::npos) {
            handleIpcLine(m_ipcBuffer.substr(0, newline));
            m_ipcBuffer.erase(0, newline + 1);
            newline = m_ipcBuffer.find('\n');
          }
          if (m_ipcBuffer.size() > 64 * 1024) {
            m_ipcBuffer.clear();
          }
          if ((fds[i].revents & (POLLHUP | POLLERR)) != 0) {
            closeFds();
            reapChild();
          }
        }
      }
    }
  }

} // namespace mpdplayer
