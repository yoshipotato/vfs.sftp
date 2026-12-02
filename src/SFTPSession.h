/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <kodi/addon-instance/VFS.h>
#include <libssh/libssh.h>
#include <libssh/sftp.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class CSFTPSession
{
public:
  /*!
   \param url  Kodi URL (user, password, port)
   \param host Host actually connected to (the WinINET proxy host when one is set,
               otherwise the URL hostname)
   */
  CSFTPSession(const kodi::addon::VFSUrl& url, const std::string& host);
  virtual ~CSFTPSession();

  //! Reconnects if the session is down (rate limited). Returns true when connected.
  bool EnsureConnected();
  //! Drops the current connection and connects again (with retries).
  bool Reconnect();
  //! True when the last failure looks like a dropped/timed out connection.
  bool IsConnectionError();
  //! Bumped on every (re)connect. File handles from an older generation are invalid.
  unsigned int Generation() const { return m_generation; }

  sftp_file CreateFileHande(const std::string& file,
                            mode_t mode,
                            unsigned int* generation = nullptr);
  //! Closes the handle, but only if it belongs to the current connection generation.
  void CloseFileHandle(sftp_file handle, unsigned int generation);
  bool GetDirectory(const std::string& base,
                    const std::string& folder,
                    std::vector<kodi::vfs::CDirEntry>& items);
  bool DirectoryExists(const std::string& path);
  bool FileExists(const std::string& path);
  int Stat(const std::string& path, kodi::vfs::FileStatus& buffer);
  int Seek(sftp_file handle, uint64_t position);
  int Read(sftp_file handle, void* buffer, size_t length);
  int Write(sftp_file handle, const void* buffer, size_t length);
  int64_t GetPosition(sftp_file handle);
  bool IsIdle();
  bool DeleteFile(const std::string& path);
  bool DeleteDirectory(const std::string& path);
  bool MakeDirectory(const std::string& path);
  bool RenameFile(const std::string& path_from, const std::string& path_to);

private:
  bool VerifyKnownHost(ssh_session session);
  enum class ConnectResult
  {
    OK,
    RETRY, // network/timeout problem, worth trying again
    FATAL // bad credentials, host key mismatch etc., retrying won't help
  };
  bool Connect();
  ConnectResult ConnectOnce();
  bool RunWithRetry(const std::function<int()>& op);
  void Disconnect();
  bool GetItemPermissions(const std::string& path, uint32_t& permissions);
  sftp_attributes StatAttributes(const std::string& path);
  bool GetDirectoryOnce(const std::string& base,
                        const std::string& folder,
                        std::vector<kodi::vfs::CDirEntry>& items,
                        bool& connectionError);
  std::recursive_mutex m_lock;

  // Pipelined read-ahead. libssh's sftp_read() sends one request and waits for its reply, so
  // throughput is capped at (request size / round-trip time). Instead we keep several
  // asynchronous read requests in flight per open file.
  struct ReadRequest
  {
    uint32_t id; // libssh request id
    uint32_t len; // bytes asked for
    uint64_t offset; // file offset asked for
  };
  struct ReadAhead
  {
    uint64_t pos = 0; // logical position (bytes handed to the caller)
    uint64_t reqPos = 0; // file offset of the next request to send
    uint32_t chunk = 0; // bytes per request
    size_t depth = 0; // requests to keep in flight right now (ramps up)
    bool eof = false;
    std::deque<ReadRequest> pending;
    std::vector<uint8_t> buf; // received, not yet consumed data (starts at pos)
    size_t bufOff = 0;
    // diagnostics
    uint64_t chunksLogged = 0;
    uint64_t statBytes = 0;
    std::chrono::steady_clock::time_point statStart = std::chrono::steady_clock::now();
  };
  int WaitAsyncRead(sftp_file handle, void* data, uint32_t len, uint32_t id, bool& stalled);
  void NoteStall(const char* where, uint64_t offset, size_t pending);
  int ReceiveChunk(ReadAhead& ra, sftp_file handle);
  void QuiesceReadAhead(sftp_file except = nullptr);
  ReadAhead& GetReadAhead(sftp_file handle);
  void FillReadAhead(ReadAhead& ra, sftp_file handle);
  void DrainReadAhead(ReadAhead& ra, sftp_file handle);
  void RestartReadAhead(ReadAhead& ra, sftp_file handle, uint64_t offset);
  void DropReadAhead(sftp_file handle);
  std::map<sftp_file, ReadAhead> m_readAhead;
  // Set when a read-ahead reply never arrived. Makes IsConnectionError() true so the file layer
  // reconnects, and keeps read-ahead off for this session afterwards (plain sftp_read).
  bool m_stalled = false;
  bool m_pipelineDisabled = false;

  std::string m_host;
  unsigned int m_port;
  std::string m_username;
  std::string m_password;

  std::atomic<unsigned int> m_generation{0};
  std::chrono::steady_clock::time_point m_lastConnectAttempt;

  bool m_connected = false;
  ssh_session m_session = nullptr;
  sftp_session m_sftp_session = nullptr;
  std::chrono::high_resolution_clock::time_point m_LastActive;
};

typedef std::shared_ptr<CSFTPSession> CSFTPSessionPtr;

class CSFTPSessionManager
{
public:
  static CSFTPSessionManager& Get();
  CSFTPSessionPtr CreateSession(const kodi::addon::VFSUrl& url);
  void ClearOutIdleSessions();
  void DisconnectAllSessions();

private:
  CSFTPSessionManager() {}
  CSFTPSessionManager& operator=(const CSFTPSessionManager&);
  std::recursive_mutex m_lock;
  std::map<std::string, CSFTPSessionPtr> sessions;
};
