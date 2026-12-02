/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "SFTPSession.h"
#include "WinINetProxy.h"

// ssh_set_log_callback() and ssh_logging_callback are declared here, not in libssh.h (libssh 0.9)
#include <libssh/callbacks.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <fcntl.h>
#include <thread>
#include <kodi/General.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/types.h>
#ifndef _WIN32
#include <sys/select.h>
#endif

// Timeouts and retries
static constexpr long SFTP_CONNECT_TIMEOUT_SEC = 5; // per connection attempt
static constexpr long SFTP_IO_TIMEOUT_SEC = 15; // blocking SFTP operations once connected
static constexpr int SFTP_CONNECT_ATTEMPTS = 3; // connection attempts before giving up
static constexpr int SFTP_RETRY_BASE_DELAY_MS = 1000; // delay between attempts, doubles each time
static constexpr int SFTP_RECONNECT_COOLDOWN_SEC = 5; // after a failed connect, fail fast for this long
// Read-ahead: 32 KiB is the largest read every SFTP server must support; 32 requests in flight
// (1 MiB) fills the pipe up to ~1 MiB / RTT and stays within libssh's default 2 MiB window.
static constexpr uint32_t SFTP_READ_CHUNK = 32768;
static constexpr size_t SFTP_READ_INITIAL_DEPTH = 4;
static constexpr size_t SFTP_READ_MAX_DEPTH = 8; // 256 KiB in flight is plenty for ~70 Mbit/s
// libssh (0.9.x) loops forever, without any error, when the server stops sending mid-read.
// Poll with our own deadline instead.
static constexpr int SFTP_READ_STALL_SEC = 15;
static constexpr int SFTP_READ_SLOW_MS = 1500; // log replies slower than this
static constexpr uint64_t SFTP_READ_STATS_BYTES = 32ull * 1024 * 1024; // throughput log interval
static constexpr uint64_t SFTP_READ_LOG_FIRST = 40; // chunk-level debug lines per handle
#ifndef S_ISREG
#define S_ISREG(m) ((m & _S_IFREG) != 0)
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) ((((m)) & 0170000) == (0040000))
#endif
#ifndef S_ISLNK
#define S_ISLNK(m) ((((m)) & 0170000) == (0120000))
#endif
#ifndef S_IWUSR
#define S_IWUSR 00200
#endif
#ifndef S_IRUSR
#define S_IRUSR 00400
#endif
#ifndef S_IRWXU
#define S_IRWXU 00700
#endif


// libssh's own protocol log, kept in memory (last lines only) and written to the Kodi log when a
// read stalls. It shows channel window sizes and WINDOW_ADJUST packets, which tell whether the
// server is waiting for us (flow control) or has simply gone quiet.
static std::mutex s_sshLogMutex;
static std::deque<std::string> s_sshLog;
static constexpr size_t SFTP_SSHLOG_LINES = 300;
static void SshLogCallback(int priority, const char* function, const char* buffer, void*)
{
  const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now().time_since_epoch()).count() % 1000000;
  std::string line = std::to_string(ms) + " [" + std::to_string(priority) + "] " +
                     (function ? function : "") + ": " + (buffer ? buffer : "");
  std::lock_guard<std::mutex> lock(s_sshLogMutex);
  s_sshLog.push_back(std::move(line));
  if (s_sshLog.size() > SFTP_SSHLOG_LINES)
    s_sshLog.pop_front();
}

static std::string CorrectPath(const std::string& path)
{
  if (path == "~")
    return "./";
  else if (path.substr(0, 2) == "~/")
    return "./" + path.substr(2);
  else
    return "/" + path;
}

static const char* SFTPErrorText(int sftp_error)
{
  switch (sftp_error)
  {
    case SSH_FX_OK:
      return "No error";
    case SSH_FX_EOF:
      return "End-of-file encountered";
    case SSH_FX_NO_SUCH_FILE:
      return "File doesn't exist";
    case SSH_FX_PERMISSION_DENIED:
      return "Permission denied";
    case SSH_FX_BAD_MESSAGE:
      return "Garbage received from server";
    case SSH_FX_NO_CONNECTION:
      return "No connection has been set up";
    case SSH_FX_CONNECTION_LOST:
      return "There was a connection, but we lost it";
    case SSH_FX_OP_UNSUPPORTED:
      return "Operation not supported by the server";
    case SSH_FX_INVALID_HANDLE:
      return "Invalid file handle";
    case SSH_FX_NO_SUCH_PATH:
      return "No such file or directory path exists";
    case SSH_FX_FILE_ALREADY_EXISTS:
      return "An attempt to create an already existing file or directory has been made";
    case SSH_FX_WRITE_PROTECT:
      return "We are trying to write on a write-protected filesystem";
    case SSH_FX_NO_MEDIA:
      return "No media in remote drive";
    case -1:
      return "Not a valid error code, probably called on an invalid session";
    default:
      kodi::Log(ADDON_LOG_ERROR, "SFTPErrorText: Unknown error code: %d", sftp_error);
  }
  return "Unknown error code";
}

CSFTPSession::CSFTPSession(const kodi::addon::VFSUrl& url, const std::string& host)
  : m_host(host),
    m_port(url.GetPort() != 0 ? url.GetPort() : 22),
    m_username(url.GetUsername()),
    m_password(url.GetPassword())
{
  kodi::Log(ADDON_LOG_INFO, "SFTPSession: Creating new session on host '%s:%u' with user '%s'",
            m_host.c_str(), m_port, m_username.c_str());
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  Connect();

  m_LastActive = std::chrono::high_resolution_clock::now();
}

CSFTPSession::~CSFTPSession()
{
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  Disconnect();
}

sftp_file CSFTPSession::CreateFileHande(const std::string& file,
                                        mode_t mode,
                                        unsigned int* generation)
{
  if (EnsureConnected())
  {
    std::unique_lock<std::recursive_mutex> lock(m_lock);
    QuiesceReadAhead();
    m_LastActive = std::chrono::high_resolution_clock::now();
    sftp_file handle = sftp_open(m_sftp_session, CorrectPath(file).c_str(), mode, S_IRUSR | S_IWUSR);
    if (!handle && IsConnectionError())
    {
      kodi::Log(ADDON_LOG_WARNING, "SFTPSession: Connection lost opening '%s', reconnecting",
                file.c_str());
      if (Reconnect())
        handle = sftp_open(m_sftp_session, CorrectPath(file).c_str(), mode, S_IRUSR | S_IWUSR);
    }
    if (handle)
    {
      sftp_file_set_blocking(handle);
      if (generation)
        *generation = m_generation;
      return handle;
    }
    else
      kodi::Log(ADDON_LOG_ERROR,
                "SFTPSession: Was connected but couldn't create filehandle for '%s'", file.c_str());
  }
  else
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Not connected and can't create file handle for '%s'",
              file.c_str());

  return nullptr;
}

void CSFTPSession::CloseFileHandle(sftp_file handle, unsigned int generation)
{
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  QuiesceReadAhead(handle);
  // A handle from an earlier connection points at an SFTP session that has
  // already been freed, so it must not be touched.
  if (handle && generation == m_generation && m_sftp_session)
  {
    DropReadAhead(handle);
    sftp_close(handle);
  }
}

bool CSFTPSession::GetDirectory(const std::string& base,
                                const std::string& folder,
                                std::vector<kodi::vfs::CDirEntry>& items)
{
  if (!EnsureConnected())
  {
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Not connected, can't list directory '%s'",
              folder.c_str());
    return false;
  }

  bool connectionError = false;
  if (GetDirectoryOnce(base, folder, items, connectionError))
    return true;

  if (connectionError)
  {
    kodi::Log(ADDON_LOG_WARNING, "SFTPSession: Connection lost listing '%s', reconnecting",
              folder.c_str());
    if (Reconnect())
      return GetDirectoryOnce(base, folder, items, connectionError);
  }

  return false;
}

bool CSFTPSession::GetDirectoryOnce(const std::string& base,
                                    const std::string& folder,
                                    std::vector<kodi::vfs::CDirEntry>& items,
                                    bool& connectionError)
{
  int sftp_error = SSH_FX_OK;
  connectionError = false;
  if (m_connected)
  {
    sftp_dir dir = nullptr;

    std::unique_lock<std::recursive_mutex> lock(m_lock);
    QuiesceReadAhead();
    m_LastActive = std::chrono::high_resolution_clock::now();
    dir = sftp_opendir(m_sftp_session, CorrectPath(folder).c_str());

    //Doing as little work as possible within the critical section
    if (!dir)
    {
      sftp_error = sftp_get_error(m_sftp_session);
      connectionError = IsConnectionError();
    }

    lock.unlock();

    if (!dir)
    {
      kodi::Log(ADDON_LOG_ERROR, "%s: %s for '%s'", __FUNCTION__, SFTPErrorText(sftp_error),
                folder.c_str());
    }
    else
    {
      bool read = true;
      while (read)
      {
        sftp_attributes attributes = nullptr;

        lock.lock();
        // The lock is released between calls below, so a playback Read() may have sent new
        // read-ahead requests since the last one. Collect their replies first, or this call
        // would pull them off the channel where sftp_async_read() never finds them again.
        QuiesceReadAhead();
        read = sftp_dir_eof(dir) == 0;
        attributes = sftp_readdir(m_sftp_session, dir);
        lock.unlock();

        if (attributes && (attributes->name == nullptr || strcmp(attributes->name, "..") == 0 ||
                           strcmp(attributes->name, ".") == 0))
        {
          lock.lock();
          sftp_attributes_free(attributes);
          lock.unlock();
          continue;
        }

        if (attributes)
        {
          std::string itemName = attributes->name;
          std::string localPath = folder;
          localPath.append(itemName);

          if (attributes->type == SSH_FILEXFER_TYPE_SYMLINK)
          {
            lock.lock();
            QuiesceReadAhead();
            sftp_attributes_free(attributes);
            attributes = sftp_stat(m_sftp_session, CorrectPath(localPath).c_str());
            lock.unlock();
            if (attributes == nullptr)
              continue;
          }

          kodi::vfs::CDirEntry entry;
          entry.SetLabel(itemName);

          if (itemName[0] == '.')
            entry.AddProperty("file:hidden", "true");

          entry.SetDateTime(attributes->mtime);

          if (attributes->type & SSH_FILEXFER_TYPE_DIRECTORY)
          {
            localPath.append("/");
            entry.SetFolder(true);
            entry.SetSize(0);
          }
          else
            entry.SetSize(attributes->size);

          entry.SetPath(base + localPath);
          items.push_back(entry);

          lock.lock();
          sftp_attributes_free(attributes);
          lock.unlock();
        }
        else
          read = false;
      }

      lock.lock();
      QuiesceReadAhead();
      sftp_closedir(dir);
      lock.unlock();

      return true;
    }
  }
  else
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Not connected, can't list directory '%s'",
              folder.c_str());

  return false;
}

bool CSFTPSession::DirectoryExists(const std::string& path)
{
  bool exists = false;
  uint32_t permissions = 0;
  exists = GetItemPermissions(path, permissions);
  return exists && S_ISDIR(permissions);
}

bool CSFTPSession::FileExists(const std::string& path)
{
  bool exists = false;
  uint32_t permissions = 0;
  exists = GetItemPermissions(path, permissions);
  return exists && S_ISREG(permissions);
}

sftp_attributes CSFTPSession::StatAttributes(const std::string& path)
{
  if (!EnsureConnected())
    return nullptr;

  std::unique_lock<std::recursive_mutex> lock(m_lock);
  QuiesceReadAhead();
  m_LastActive = std::chrono::high_resolution_clock::now();
  sftp_attributes attributes = sftp_stat(m_sftp_session, CorrectPath(path).c_str());
  if (!attributes && IsConnectionError())
  {
    kodi::Log(ADDON_LOG_WARNING, "SFTPSession: Connection lost reading '%s', reconnecting",
              path.c_str());
    if (Reconnect())
      attributes = sftp_stat(m_sftp_session, CorrectPath(path).c_str());
  }
  return attributes;
}

int CSFTPSession::Stat(const std::string& path, kodi::vfs::FileStatus& buffer)
{
  if (EnsureConnected())
  {
    sftp_attributes attributes = StatAttributes(path);

    if (attributes)
    {
      buffer.SetSize(attributes->size);
      buffer.SetModificationTime(attributes->mtime);
      buffer.SetAccessTime(attributes->atime);

      if S_ISDIR (attributes->permissions)
        buffer.SetIsDirectory(true);
      else if S_ISREG (attributes->permissions)
        buffer.SetIsRegular(true);

      sftp_attributes_free(attributes);
      return 0;
    }
    else
    {
      kodi::Log(ADDON_LOG_ERROR, "SFTPSession::Stat - Failed to get attributes for '%s'",
                path.c_str());
      return -1;
    }
  }
  else
  {
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession::Stat - Failed because not connected for '%s'",
              path.c_str());
    return -1;
  }
}

/*!
 * Wait until the session's socket has data (or [ms] have passed). In non-blocking mode libssh 0.9
 * reads only a few KiB per sftp_async_read() call before returning SSH_AGAIN. Sleeping a fixed
 * millisecond after each of those calls capped throughput at a few MB/s (and on Windows a 1 ms
 * sleep is often longer), so wait on the socket instead: this returns immediately while data is
 * flowing and only blocks when the connection is really idle.
 */
static void WaitSocketReadable(ssh_session session, int ms)
{
  socket_t fd = ssh_get_fd(session);
  if (fd == SSH_INVALID_SOCKET)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return;
  }
  fd_set rfds;
  FD_ZERO(&rfds);
  FD_SET(fd, &rfds);
  timeval tv;
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  select(static_cast<int>(fd) + 1, &rfds, nullptr, nullptr, &tv);
}

/*! sftp_async_read() with a deadline. Sets [stalled] if no reply arrived in time. */
int CSFTPSession::WaitAsyncRead(sftp_file handle, void* data, uint32_t len, uint32_t id, bool& stalled)
{
  stalled = false;
  sftp_file_set_nonblocking(handle); // makes libssh return SSH_AGAIN instead of waiting forever
  const auto start = std::chrono::steady_clock::now();
  int n;
  while ((n = sftp_async_read(handle, data, len, id)) == SSH_AGAIN)
  {
    if (std::chrono::steady_clock::now() - start > std::chrono::seconds(SFTP_READ_STALL_SEC))
    {
      stalled = true;
      n = SSH_ERROR;
      break;
    }
    WaitSocketReadable(m_session, 20);
  }
  sftp_file_set_blocking(handle);
  return n;
}

void CSFTPSession::NoteStall(const char* where, uint64_t offset, size_t pending)
{
  kodi::Log(ADDON_LOG_WARNING,
            "SFTPSession: no reply to read-ahead request for %d s (%s, offset %llu, %zu requests "
            "in flight). Turning read-ahead off for this server and reconnecting.",
            SFTP_READ_STALL_SEC, where, static_cast<unsigned long long>(offset), pending);
  // Is the server silent (nothing to read on the socket) or is libssh not draining data?
  int readable = -1;
  socket_t fd = ssh_get_fd(m_session);
  if (fd != SSH_INVALID_SOCKET)
  {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    readable = select(static_cast<int>(fd) + 1, &rfds, nullptr, nullptr, &tv) > 0 ? 1 : 0;
  }
  kodi::Log(ADDON_LOG_WARNING,
            "SFTPSession: stall diagnostics: socket readable=%d (1 = data waiting for libssh, 0 = "
            "server/proxy sent nothing), connected=%d, ssh error='%s'",
            readable, ssh_is_connected(m_session), ssh_get_error(m_session));
  {
    std::lock_guard<std::mutex> lock(s_sshLogMutex);
    kodi::Log(ADDON_LOG_WARNING, "SFTPSession: last %zu libssh log lines follow (ms [level] function: text)",
              s_sshLog.size());
    for (const std::string& line : s_sshLog)
      kodi::Log(ADDON_LOG_WARNING, "libssh %s", line.c_str());
  }
  m_stalled = true;
  m_pipelineDisabled = true;
}

CSFTPSession::ReadAhead& CSFTPSession::GetReadAhead(sftp_file handle)
{
  auto it = m_readAhead.find(handle);
  if (it == m_readAhead.end())
  {
    ReadAhead ra;
    ra.pos = ra.reqPos = sftp_tell64(handle);
    ra.chunk = SFTP_READ_CHUNK;
    ra.depth = SFTP_READ_INITIAL_DEPTH;
    it = m_readAhead.emplace(handle, std::move(ra)).first;
  }
  return it->second;
}

/*! Send read requests until [ra.depth] are in flight. */
void CSFTPSession::FillReadAhead(ReadAhead& ra, sftp_file handle)
{
  while (!ra.eof && ra.pending.size() < ra.depth)
  {
    int id = sftp_async_read_begin(handle, ra.chunk);
    if (id < 0)
      break;
    ra.pending.push_back({static_cast<uint32_t>(id), ra.chunk, ra.reqPos});
    ra.reqPos += ra.chunk;
  }
}

/*! Consume and discard every outstanding reply so none are left queued inside libssh. */
void CSFTPSession::DrainReadAhead(ReadAhead& ra, sftp_file handle)
{
  std::vector<uint8_t> tmp;
  while (!ra.pending.empty())
  {
    ReadRequest r = ra.pending.front();
    ra.pending.pop_front();
    tmp.resize(r.len);
    // libssh returns immediately without consuming a reply once its EOF flag is set;
    // seeking clears that flag.
    sftp_seek64(handle, 0);
    bool stalled = false;
    if (WaitAsyncRead(handle, tmp.data(), r.len, r.id, stalled) < 0)
    {
      if (stalled)
        NoteStall("draining", r.offset, ra.pending.size() + 1);
      ra.pending.clear(); // connection trouble; nothing more we can do
      break;
    }
  }
}

/*! Throw away in-flight requests and start requesting again from [offset]. */
void CSFTPSession::RestartReadAhead(ReadAhead& ra, sftp_file handle, uint64_t offset)
{
  DrainReadAhead(ra, handle);
  sftp_seek64(handle, offset);
  ra.reqPos = offset;
  ra.eof = false;
}

void CSFTPSession::DropReadAhead(sftp_file handle)
{
  auto it = m_readAhead.find(handle);
  if (it == m_readAhead.end())
    return;
  DrainReadAhead(it->second, handle);
  m_readAhead.erase(it);
}

int CSFTPSession::Seek(sftp_file handle, uint64_t position)
{
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  m_LastActive = std::chrono::high_resolution_clock::now();
  auto it = m_readAhead.find(handle);
  if (it == m_readAhead.end())
    return sftp_seek64(handle, position);

  ReadAhead& ra = it->second;
  if (position == ra.pos)
    return 0; // Kodi seeks to the current position a lot; keep the pipeline

  // Seeking inside data we already received: just skip forward/back in the buffer.
  uint64_t bufStart = ra.pos - ra.bufOff;
  if (position >= bufStart && position <= bufStart + ra.buf.size())
  {
    ra.bufOff = static_cast<size_t>(position - bufStart);
    ra.pos = position;
    return 0;
  }

  kodi::Log(ADDON_LOG_DEBUG, "SFTPSession: seek %llu -> %llu, dropping %zu requests in flight",
            static_cast<unsigned long long>(ra.pos), static_cast<unsigned long long>(position),
            ra.pending.size());
  ra.buf.clear();
  ra.bufOff = 0;
  ra.pos = position;
  ra.depth = SFTP_READ_INITIAL_DEPTH;
  RestartReadAhead(ra, handle, position);
  return 0;
}

/*!
 * Take the oldest in-flight reply and append it to ra.buf.
 * Returns 1 = data appended, 0 = end of file, -1 = error, -2 = stalled.
 * libssh's sftp_async_read() only finds a reply that is still on the wire: if some other SFTP call
 * already pulled it off the channel and queued it, it is never found again. So replies must be
 * collected before any other request is sent on the session (see QuiesceReadAhead()).
 */
int CSFTPSession::ReceiveChunk(ReadAhead& ra, sftp_file handle)
{
  ReadRequest r = ra.pending.front();
  ra.pending.pop_front();
  const size_t old = ra.buf.size();
  ra.buf.resize(old + r.len);

  const auto waitStart = std::chrono::steady_clock::now();
  bool stalled = false;
  int n = WaitAsyncRead(handle, ra.buf.data() + old, r.len, r.id, stalled);
  const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - waitStart).count();
  // NOTE: do not shrink to [old] here and grow again later: std::vector::resize() growth
  // value-initialises (zero-fills) the new elements, which would wipe the data just received.
  // Shrink once, directly to the size actually received.

  if (stalled)
  {
    ra.buf.resize(old);
    NoteStall("reading", r.offset, ra.pending.size() + 1);
    return -2;
  }
  if (waitMs >= SFTP_READ_SLOW_MS)
    kodi::Log(ADDON_LOG_WARNING,
              "SFTPSession: slow reply (%lld ms) for offset %llu, %zu requests in flight",
              static_cast<long long>(waitMs), static_cast<unsigned long long>(r.offset),
              ra.pending.size());
  if (ra.chunksLogged < SFTP_READ_LOG_FIRST)
  {
    ++ra.chunksLogged;
    kodi::Log(ADDON_LOG_DEBUG,
              "SFTPSession: read-ahead offset %llu asked %u got %d in %lld ms (depth %zu, %zu in "
              "flight)",
              static_cast<unsigned long long>(r.offset), r.len, n, static_cast<long long>(waitMs),
              ra.depth, ra.pending.size());
  }

  if (n < 0)
  {
    // Don't touch libssh further than a local seek: the connection may be dead and
    // IsConnectionError() needs the original error state.
    ra.buf.resize(old);
    ra.pending.clear();
    ra.eof = false;
    ra.reqPos = ra.pos + (ra.buf.size() - ra.bufOff);
    sftp_seek64(handle, ra.reqPos);
    return -1;
  }
  if (n == 0)
  {
    // End of file: whatever is still in flight lies past it. Collect those replies now,
    // before any other call could pull them off the channel.
    ra.buf.resize(old);
    ra.eof = true;
    DrainReadAhead(ra, handle);
    return 0;
  }

  ra.buf.resize(old + static_cast<size_t>(n)); // shrink only (n <= r.len): data is preserved
  if (static_cast<uint32_t>(n) < r.len)
  {
    // Short reply (server caps read size, or last block of the file). The requests already in
    // flight are at the wrong offsets, so discard them and carry on from the right spot.
    if (n >= 4096)
      ra.chunk = static_cast<uint32_t>(n);
    RestartReadAhead(ra, handle, r.offset + static_cast<uint64_t>(n));
  }
  else if (ra.depth < SFTP_READ_MAX_DEPTH)
  {
    ra.depth = std::min<size_t>(ra.depth * 2, SFTP_READ_MAX_DEPTH);
  }
  return 1;
}

/*!
 * Collect every outstanding read-ahead reply (of all handles except [except]) into the handles'
 * buffers. The data is not wasted: requests are sequential, so it is simply read early.
 * Must run before any other SFTP request is sent on this session.
 */
void CSFTPSession::QuiesceReadAhead(sftp_file except)
{
  if (m_readAhead.empty() || m_stalled)
    return;
  for (auto& kv : m_readAhead)
  {
    if (kv.first == except)
      continue;
    ReadAhead& ra = kv.second;
    while (!ra.pending.empty() && !m_stalled)
    {
      if (ReceiveChunk(ra, kv.first) <= 0)
        break;
    }
  }
}

int CSFTPSession::Read(sftp_file handle, void* buffer, size_t length)
{
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  m_LastActive = std::chrono::high_resolution_clock::now();

  if (m_stalled)
    return -1; // IsConnectionError() reports this; the caller reconnects and retries
  if (m_pipelineDisabled)
    return sftp_read(handle, buffer, length);

  QuiesceReadAhead(handle); // other open files must not have requests in flight
  ReadAhead& ra = GetReadAhead(handle);
  uint8_t* out = static_cast<uint8_t*>(buffer);
  size_t copied = 0;

  // After EOF, ask the server again (the file may have grown), like plain sftp_read would.
  if (ra.eof && ra.bufOff >= ra.buf.size())
    RestartReadAhead(ra, handle, ra.pos);

  while (copied < length)
  {
    if (ra.bufOff < ra.buf.size())
    {
      size_t n = std::min(length - copied, ra.buf.size() - ra.bufOff);
      std::memcpy(out + copied, ra.buf.data() + ra.bufOff, n);
      ra.bufOff += n;
      ra.pos += n;
      copied += n;
      ra.statBytes += n;
      if (ra.statBytes >= SFTP_READ_STATS_BYTES)
      {
        const auto now = std::chrono::steady_clock::now();
        const double sec = std::chrono::duration<double>(now - ra.statStart).count();
        kodi::Log(ADDON_LOG_INFO, "SFTPSession: read-ahead at %llu MiB: %.1f MB/s (depth %zu)",
                  static_cast<unsigned long long>(ra.pos >> 20),
                  sec > 0 ? ra.statBytes / 1e6 / sec : 0.0, ra.depth);
        ra.statBytes = 0;
        ra.statStart = now;
      }
      continue;
    }
    ra.buf.clear();
    ra.bufOff = 0;

    if (ra.eof)
      break;

    FillReadAhead(ra, handle);
    if (ra.pending.empty())
      return copied > 0 ? static_cast<int>(copied) : -1;

    int rc = ReceiveChunk(ra, handle);
    if (rc == -2)
    {
      m_readAhead.erase(handle); // invalidates [ra]
      return copied > 0 ? static_cast<int>(copied) : -1;
    }
    if (rc < 0)
      return copied > 0 ? static_cast<int>(copied) : -1;
    if (rc == 0)
      break; // end of file
  }
  return static_cast<int>(copied);
}

int CSFTPSession::Write(sftp_file handle, const void* buffer, size_t length)
{
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  QuiesceReadAhead(handle);
  m_LastActive = std::chrono::high_resolution_clock::now();
  auto it = m_readAhead.find(handle);
  if (it != m_readAhead.end())
  {
    // Reading and writing the same handle: go back to plain, position-exact I/O.
    uint64_t pos = it->second.pos;
    DropReadAhead(handle);
    sftp_seek64(handle, pos);
  }
  int result = sftp_write(handle, buffer, length);
  return result;
}

int64_t CSFTPSession::GetPosition(sftp_file handle)
{
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  m_LastActive = std::chrono::high_resolution_clock::now();
  auto it = m_readAhead.find(handle);
  if (it != m_readAhead.end())
    return static_cast<int64_t>(it->second.pos);
  return sftp_tell64(handle);
}

bool CSFTPSession::IsIdle()
{
  std::chrono::high_resolution_clock::time_point now = std::chrono::high_resolution_clock::now();
  return static_cast<int>(
             std::chrono::duration_cast<std::chrono::milliseconds>(now - m_LastActive).count()) >
         90000;
}

bool CSFTPSession::DeleteFile(const std::string& path)
{
  return RunWithRetry([&]() { return sftp_unlink(m_sftp_session, CorrectPath(path).c_str()); });
}

bool CSFTPSession::DeleteDirectory(const std::string& path)
{
  return RunWithRetry([&]() { return sftp_rmdir(m_sftp_session, CorrectPath(path).c_str()); });
}

bool CSFTPSession::MakeDirectory(const std::string& path)
{
  return RunWithRetry([&]() { return sftp_mkdir(m_sftp_session, CorrectPath(path).c_str(), S_IRWXU); });
}

bool CSFTPSession::RenameFile(const std::string& path_from, const std::string& path_to)
{
  return RunWithRetry([&]() {
    return sftp_rename(m_sftp_session, CorrectPath(path_from).c_str(),
                       CorrectPath(path_to).c_str());
  });
}

bool CSFTPSession::VerifyKnownHost(ssh_session session)
{
#if !(LIBSSH_VERSION_MAJOR == 0 && LIBSSH_VERSION_MINOR < 8)
  // Code used on libssh 0.8.0 and above
  // See https://api.libssh.org/stable/deprecated.html
  switch (ssh_session_is_known_server(session))
  {
    case SSH_KNOWN_HOSTS_OK:
      return true;
    case SSH_KNOWN_HOSTS_CHANGED:
      kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Server that was known has changed");
      return false;
    case SSH_KNOWN_HOSTS_OTHER:
      kodi::Log(ADDON_LOG_ERROR,
                "SFTPSession: The host key for this server was not found but an other type of key "
                "exists. An attacker might change the default server key to confuse your client "
                "into thinking the key does not exist");
      return false;
    case SSH_KNOWN_HOSTS_NOT_FOUND:
      kodi::Log(ADDON_LOG_INFO, "SFTPSession: Server file was not found, creating a new one");
    case SSH_KNOWN_HOSTS_UNKNOWN:
      kodi::Log(ADDON_LOG_INFO, "SFTPSession: Server unkown, we trust it for now");
      if (ssh_session_update_known_hosts(session) != SSH_OK)
      {
        kodi::Log(ADDON_LOG_ERROR, "CSFTPSession: Failed to save host '%s'", strerror(errno));
        return false;
      }

      return true;
    case SSH_KNOWN_HOSTS_ERROR:
      kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to verify host '%s'", ssh_get_error(session));
      return false;
  }
#else
  switch (ssh_is_server_known(session))
  {
    case SSH_SERVER_KNOWN_OK:
      return true;
    case SSH_SERVER_KNOWN_CHANGED:
      kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Server that was known has changed");
      return false;
    case SSH_SERVER_FOUND_OTHER:
      kodi::Log(ADDON_LOG_ERROR,
                "SFTPSession: The host key for this server was not found but an other type of key "
                "exists. An attacker might change the default server key to confuse your client "
                "into thinking the key does not exist");
      return false;
    case SSH_SERVER_FILE_NOT_FOUND:
      kodi::Log(ADDON_LOG_INFO, "SFTPSession: Server file was not found, creating a new one");
    case SSH_SERVER_NOT_KNOWN:
      kodi::Log(ADDON_LOG_INFO, "SFTPSession: Server unkown, we trust it for now");
      if (ssh_write_knownhost(session) < 0)
      {
        kodi::Log(ADDON_LOG_ERROR, "CSFTPSession: Failed to save host '%s'", strerror(errno));
        return false;
      }

      return true;
    case SSH_SERVER_ERROR:
      kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to verify host '%s'", ssh_get_error(session));
      return false;
  }
#endif

  return false;
}

bool CSFTPSession::Connect()
{
  int delayMs = SFTP_RETRY_BASE_DELAY_MS;
  for (int attempt = 1; attempt <= SFTP_CONNECT_ATTEMPTS; ++attempt)
  {
    ConnectResult result = ConnectOnce();
    if (result == ConnectResult::OK)
    {
      if (attempt > 1)
        kodi::Log(ADDON_LOG_INFO, "SFTPSession: Connected to '%s:%u' on attempt %d",
                  m_host.c_str(), m_port, attempt);
      return true;
    }

    Disconnect();

    if (result == ConnectResult::FATAL)
      break;

    if (attempt < SFTP_CONNECT_ATTEMPTS)
    {
      kodi::Log(ADDON_LOG_WARNING,
                "SFTPSession: Connection attempt %d/%d to '%s:%u' failed, retrying in %d ms",
                attempt, SFTP_CONNECT_ATTEMPTS, m_host.c_str(), m_port, delayMs);
      std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
      delayMs *= 2;
    }
  }

  kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Giving up connecting to '%s:%u'", m_host.c_str(),
            m_port);
  m_lastConnectAttempt = std::chrono::steady_clock::now();
  return false;
}

CSFTPSession::ConnectResult CSFTPSession::ConnectOnce()
{
  long timeout = SFTP_CONNECT_TIMEOUT_SEC;
  unsigned int port = m_port;
  m_connected = false;
  m_session = nullptr;
  m_sftp_session = nullptr;

  m_session = ssh_new();
  if (m_session == nullptr)
  {
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to initialize session for host '%s'",
              m_host.c_str());
    return ConnectResult::FATAL;
  }

  if (ssh_options_set(m_session, SSH_OPTIONS_USER, m_username.c_str()) < 0)
  {
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to set username '%s' for session",
              m_username.c_str());
    return ConnectResult::FATAL;
  }

  if (ssh_options_set(m_session, SSH_OPTIONS_HOST, m_host.c_str()) < 0)
  {
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to set host '%s' for session",
              m_host.c_str());
    return ConnectResult::FATAL;
  }

  if (ssh_options_set(m_session, SSH_OPTIONS_PORT, &port) < 0)
  {
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to set port '%u' for session", port);
    return ConnectResult::FATAL;
  }

#if defined(TARGET_DARWIN_IOS) || defined(TARGET_WINDOWS_STORE)
  std::string sshFolder = kodi::vfs::TranslateSpecialProtocol("special://home/.ssh");
  if (ssh_options_set(m_session, SSH_OPTIONS_SSH_DIR, sshFolder.c_str()) < 0)
  {
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to set .ssh folder to '%s' for session",
              sshFolder.c_str());
    return ConnectResult::FATAL;
  }
#endif

  ssh_set_log_callback(SshLogCallback);
  int verbosity = SSH_LOG_PROTOCOL;
  ssh_options_set(m_session, SSH_OPTIONS_LOG_VERBOSITY, &verbosity);
  ssh_options_set(m_session, SSH_OPTIONS_TIMEOUT, &timeout);

  if (ssh_connect(m_session))
  {
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to connect '%s'", ssh_get_error(m_session));
    return ConnectResult::RETRY;
  }

  if (!VerifyKnownHost(m_session))
  {
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Host is not known '%s'", ssh_get_error(m_session));
    return ConnectResult::FATAL;
  }

  int noAuth = SSH_AUTH_DENIED;
  if ((noAuth = ssh_userauth_none(m_session, nullptr)) == SSH_AUTH_ERROR)
  {
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to authenticate via guest '%s'",
              ssh_get_error(m_session));
    return ConnectResult::RETRY;
  }

  int method = ssh_userauth_list(m_session, nullptr);

  // Try to authenticate with public key first
  int publicKeyAuth = SSH_AUTH_DENIED;
  if (method & SSH_AUTH_METHOD_PUBLICKEY &&
      (publicKeyAuth = ssh_userauth_publickey_auto(m_session, nullptr, nullptr)) == SSH_AUTH_ERROR)
  {
    kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to authenticate via publickey '%s'",
              ssh_get_error(m_session));
    return ConnectResult::RETRY;
  }

  // Try to authenticate with password
  int passwordAuth = SSH_AUTH_DENIED;
  if (method & SSH_AUTH_METHOD_PASSWORD)
  {
    if (publicKeyAuth != SSH_AUTH_SUCCESS &&
        (passwordAuth = ssh_userauth_password(m_session, m_username.c_str(),
                                              m_password.c_str())) == SSH_AUTH_ERROR)
    {
      kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to authenticate via password '%s'",
                ssh_get_error(m_session));
      return ConnectResult::RETRY;
    }
  }
  else if (!m_password.empty())
  {
    kodi::Log(ADDON_LOG_ERROR,
              "SFTPSession: Password present, but server does not support password authentication");
  }

  if (noAuth == SSH_AUTH_SUCCESS || publicKeyAuth == SSH_AUTH_SUCCESS ||
      passwordAuth == SSH_AUTH_SUCCESS)
  {
    m_sftp_session = sftp_new(m_session);

    if (m_sftp_session == nullptr)
    {
      kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to initialize channel '%s'",
                ssh_get_error(m_session));
      return ConnectResult::RETRY;
    }

    if (sftp_init(m_sftp_session))
    {
      kodi::Log(ADDON_LOG_ERROR, "SFTPSession: Failed to initialize sftp '%s'",
                ssh_get_error(m_session));
      return ConnectResult::RETRY;
    }

    // Longer timeout for normal operations than for the initial connect
    long ioTimeout = SFTP_IO_TIMEOUT_SEC;
    ssh_options_set(m_session, SSH_OPTIONS_TIMEOUT, &ioTimeout);

    m_connected = true;
    m_generation++;
    return ConnectResult::OK;
  }

  // Wrong user/password or key: retrying won't help.
  kodi::Log(ADDON_LOG_ERROR, "SFTPSession: No authentication method successful");
  return ConnectResult::FATAL;
}

void CSFTPSession::Disconnect()
{
  m_readAhead.clear(); // handles die with the SFTP session; nothing to drain
  m_stalled = false;
  if (m_sftp_session)
  {
    sftp_free(m_sftp_session);
    // Any open file handles belonged to the freed SFTP session.
    m_generation++;
  }

  if (m_session)
  {
    ssh_disconnect(m_session);
    ssh_free(m_session);
  }

  m_sftp_session = nullptr;
  m_session = nullptr;
  m_connected = false;
}

bool CSFTPSession::EnsureConnected()
{
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  if (m_connected && m_session && ssh_is_connected(m_session))
    return true;

  // Don't block every Kodi request on a server that just failed to answer.
  auto sinceLastFailure = std::chrono::steady_clock::now() - m_lastConnectAttempt;
  if (sinceLastFailure < std::chrono::seconds(SFTP_RECONNECT_COOLDOWN_SEC))
    return false;

  if (m_session)
    kodi::Log(ADDON_LOG_WARNING, "SFTPSession: Connection to '%s:%u' was lost, reconnecting",
              m_host.c_str(), m_port);
  Disconnect();
  return Connect();
}

bool CSFTPSession::Reconnect()
{
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  Disconnect();
  return EnsureConnected();
}

bool CSFTPSession::IsConnectionError()
{
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  if (m_stalled || !m_connected || !m_session || !ssh_is_connected(m_session))
    return true;

  if (ssh_get_error_code(m_session) == SSH_FATAL)
    return true;

  if (m_sftp_session)
  {
    int error = sftp_get_error(m_sftp_session);
    if (error == SSH_FX_CONNECTION_LOST || error == SSH_FX_NO_CONNECTION)
      return true;
  }

  return false;
}

bool CSFTPSession::RunWithRetry(const std::function<int()>& op)
{
  if (!EnsureConnected())
    return false;

  std::unique_lock<std::recursive_mutex> lock(m_lock);
  QuiesceReadAhead();
  m_LastActive = std::chrono::high_resolution_clock::now();
  int result = op();
  if (result != 0 && IsConnectionError())
  {
    kodi::Log(ADDON_LOG_WARNING, "SFTPSession: Connection lost, reconnecting and retrying");
    if (Reconnect())
      result = op();
  }
  return result == 0;
}

/*!
 \brief Gets POSIX compatible permissions information about the specified file or directory.
 \param path Remote SSH path to the file or directory.
 \param permissions POSIX compatible permissions information for the file or directory (if it exists). i.e. can use macros S_ISDIR() etc.
 \return Returns \e true, if it was possible to get permissions for the file or directory, \e false otherwise.
 */
bool CSFTPSession::GetItemPermissions(const std::string& path, uint32_t& permissions)
{
  bool gotPermissions = false;
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  QuiesceReadAhead();
  sftp_attributes attributes = StatAttributes(path);
  if (attributes)
  {
    if (attributes->flags & SSH_FILEXFER_ATTR_PERMISSIONS)
    {
      permissions = attributes->permissions;
      gotPermissions = true;
    }

    sftp_attributes_free(attributes);
  }
  return gotPermissions;
}

CSFTPSessionManager& CSFTPSessionManager::Get()
{
  static CSFTPSessionManager instance;

  return instance;
}

CSFTPSessionPtr CSFTPSessionManager::CreateSession(const kodi::addon::VFSUrl& url)
{
  // Check if url contains port, else fallback to 22 (default)
  unsigned int port = url.GetPort();
  if (port == 0)
    port = 22;

  // Connect to the host of the Windows (WinINET) proxy when one is enabled,
  // otherwise to the host in the URL. Looked up on every request so a changed
  // proxy IP gets a new session.
  std::string host = GetWinINetProxyHost();
  if (host.empty())
    host = url.GetHostname();

  std::unique_lock<std::recursive_mutex> lock(m_lock);
  std::string key = url.GetUsername() + ":" + url.GetPassword() + "@" + host + ":" +
                    std::to_string(port);
  CSFTPSessionPtr ptr = sessions[key];
  if (ptr == nullptr)
  {
    if (host != url.GetHostname())
      kodi::Log(ADDON_LOG_INFO, "SFTPSession: Using WinINET proxy host '%s' instead of '%s'",
                host.c_str(), url.GetHostname().c_str());
    ptr = CSFTPSessionPtr(new CSFTPSession(url, host));
    sessions[key] = ptr;
  }
  else
  {
    // A cached session that failed or dropped gets another chance (rate limited).
    ptr->EnsureConnected();
  }

  return ptr;
}

void CSFTPSessionManager::ClearOutIdleSessions()
{
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  for (std::map<std::string, CSFTPSessionPtr>::iterator iter = sessions.begin();
       iter != sessions.end();)
  {
    if (iter->second->IsIdle())
      sessions.erase(iter++);
    else
      iter++;
  }
}

void CSFTPSessionManager::DisconnectAllSessions()
{
  std::unique_lock<std::recursive_mutex> lock(m_lock);
  sessions.clear();
}
