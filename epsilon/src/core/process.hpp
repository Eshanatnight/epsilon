#pragma once

#include <array>
#include <cstddef>
#include <cstdio>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <wchar.h>
#include <algorithm>
#include <cstdlib>
#include <cwctype>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

struct PipeDeleter {
  void operator()(std::FILE* f) const noexcept {
#if defined(_WIN32)
    if (f) ::_pclose(f);
#else
    if (f) ::pclose(f);
#endif
  }
};

using UniquePipe = std::unique_ptr<std::FILE, PipeDeleter>;

class UniqueFd {
 public:
  UniqueFd() = default;
  explicit UniqueFd(int fd) noexcept : fd_(fd) {}
  ~UniqueFd() { reset(); }

  UniqueFd(const UniqueFd&) = delete;
  UniqueFd& operator=(const UniqueFd&) = delete;

  UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  UniqueFd& operator=(UniqueFd&& other) noexcept {
    if (this != &other) {
      reset();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }

  [[nodiscard]] int get() const noexcept { return fd_; }
  [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }

  int release() noexcept { return std::exchange(fd_, -1); }

  void reset(int new_fd = -1) noexcept {
    if (fd_ >= 0) {
#if defined(_WIN32)
      ::_close(fd_);
#else
      ::close(fd_);
#endif
    }
    fd_ = new_fd;
  }

 private:
  int fd_ = -1;
};

[[nodiscard]] inline std::ptrdiff_t pipe_read(int fd, void* buf, std::size_t n) {
#if defined(_WIN32)
  return ::_read(fd, buf, static_cast<unsigned int>(n));
#else
  return ::read(fd, buf, n);
#endif
}

[[nodiscard]] inline std::ptrdiff_t pipe_write(int fd, const void* buf, std::size_t n) {
#if defined(_WIN32)
  return ::_write(fd, buf, static_cast<unsigned int>(n));
#else
  return ::write(fd, buf, n);
#endif
}

[[nodiscard]] inline std::expected<std::string, int> run_shell_capture(const std::string& cmd) {
#if defined(_WIN32)
  UniquePipe pipe(::_popen(cmd.c_str(), "r"));
#else
  UniquePipe pipe(::popen(cmd.c_str(), "r"));
#endif
  if (!pipe) return std::unexpected(-1);
  std::string out;
  std::array<char, 1024> buf{};
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe.get()) != nullptr) {
    out.append(buf.data());
  }
#if defined(_WIN32)
  const int rc = ::_pclose(pipe.release());
#else
  const int rc = ::pclose(pipe.release());
#endif
  if (rc != 0) return std::unexpected(rc);
  return out;
}

#if defined(_WIN32)

[[nodiscard]] inline std::wstring utf8_to_wide(std::string_view s) {
  if (s.empty()) return std::wstring();
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring out(static_cast<std::size_t>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
  return out;
}

[[nodiscard]] inline std::string wide_to_utf8(std::wstring_view s) {
  if (s.empty()) return std::string();
  const int n =
      ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<std::size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
  return out;
}

// Builds a Win32 command line from argv, applying the standard backslash/quote-doubling
// quoting rules CreateProcessW's argument parser expects (there is no argv array API).
[[nodiscard]] inline std::wstring win_build_command_line(const std::vector<std::string>& argv) {
  std::wstring cmd;
  for (std::size_t i = 0; i < argv.size(); ++i) {
    if (i > 0) cmd += L' ';
    const std::wstring arg = utf8_to_wide(argv[i]);
    const bool needs_quotes = arg.empty() || arg.find_first_of(L" \t\"") != std::wstring::npos;
    if (!needs_quotes) {
      cmd += arg;
      continue;
    }
    cmd += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
      if (c == L'\\') {
        ++backslashes;
        continue;
      }
      if (c == L'"') {
        cmd.append(backslashes * 2 + 1, L'\\');
        backslashes = 0;
        cmd += L'"';
        continue;
      }
      cmd.append(backslashes, L'\\');
      backslashes = 0;
      cmd += c;
    }
    cmd.append(backslashes * 2, L'\\');
    cmd += L'"';
  }
  return cmd;
}

// Builds a CreateProcessW environment block: current process environment plus/overriding
// the given KEY=VALUE pairs, sorted case-insensitively and double-null-terminated, as
// required by the Windows API docs. Mirrors the POSIX fork-child `setenv(...)` calls.
[[nodiscard]] inline std::vector<wchar_t> win_build_environment_block(
    const std::vector<std::pair<std::string, std::string>>& overrides) {
  std::vector<std::pair<std::wstring, std::wstring>> entries;
  if (wchar_t* env_strs = ::GetEnvironmentStringsW()) {
    for (const wchar_t* p = env_strs; *p != L'\0';) {
      const std::wstring entry(p);
      const auto eq = entry.find(L'=');
      if (eq != std::wstring::npos && eq > 0) entries.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
      p += entry.size() + 1;
    }
    ::FreeEnvironmentStringsW(env_strs);
  }
  auto same_key = [](const std::wstring& a, const std::wstring& b) {
    return a.size() == b.size() &&
          std::equal(a.begin(), a.end(), b.begin(),
                      [](wchar_t x, wchar_t y) { return ::towupper(x) == ::towupper(y); });
  };
  for (const auto& [key, value] : overrides) {
    const std::wstring wkey = utf8_to_wide(key);
    const std::wstring wvalue = utf8_to_wide(value);
    const auto it = std::find_if(entries.begin(), entries.end(),
                                 [&](const auto& e) { return same_key(e.first, wkey); });
    if (it != entries.end()) it->second = wvalue;
    else entries.emplace_back(wkey, wvalue);
  }
  std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
    return ::_wcsicmp(a.first.c_str(), b.first.c_str()) < 0;
  });
  std::vector<wchar_t> block;
  for (const auto& [key, value] : entries) {
    const std::wstring line = key + L'=' + value;
    block.insert(block.end(), line.begin(), line.end());
    block.push_back(L'\0');
  }
  block.push_back(L'\0');
  return block;
}

// Creates a pipe for talking to a child process. `child_reads` selects which end the child
// uses (true for the child's stdin, false for its stdout/stderr); that end is left
// inheritable, the parent's end is explicitly marked non-inheritable, mirroring the
// dup2-then-close-the-other-end discipline the POSIX code uses.
[[nodiscard]] inline bool win_create_pipe(HANDLE& child_end, HANDLE& parent_end, bool child_reads) {
  HANDLE read_h = nullptr, write_h = nullptr;
  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  if (!::CreatePipe(&read_h, &write_h, &sa, 0)) return false;
  if (child_reads) {
    child_end = read_h;
    parent_end = write_h;
  } else {
    child_end = write_h;
    parent_end = read_h;
  }
  return ::SetHandleInformation(parent_end, HANDLE_FLAG_INHERIT, 0) != 0;
}

enum class PipeReadStatus { Data, WouldBlock, Closed };

// Non-blocking read from a pipe wrapped as a CRT fd: peeks the underlying Windows pipe
// handle so a short poll loop can match the POSIX `poll(..., 50) + read` pattern, since
// anonymous pipes have no O_NONBLOCK equivalent on Windows.
[[nodiscard]] inline PipeReadStatus win_read_pipe_nonblocking(int fd, std::string& out) {
  const HANDLE h = reinterpret_cast<HANDLE>(::_get_osfhandle(fd));
  DWORD avail = 0;
  if (!::PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) {
    return PipeReadStatus::Closed;
  }
  if (avail == 0) return PipeReadStatus::WouldBlock;
  char buf[4096];
  const int n = ::_read(fd, buf, static_cast<unsigned int>(std::min<DWORD>(avail, sizeof(buf))));
  if (n <= 0) return PipeReadStatus::Closed;
  out.append(buf, static_cast<std::size_t>(n));
  return PipeReadStatus::Data;
}

#endif // _WIN32

[[nodiscard]] inline std::expected<std::string, int> run_argv_capture(const std::vector<std::string>& args,
                                                                      const std::string& cwd = "") {
  if (args.empty()) return std::unexpected(-1);

#if defined(_WIN32)
  HANDLE read_raw = nullptr, write_raw = nullptr;
  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  if (!::CreatePipe(&read_raw, &write_raw, &sa, 0)) return std::unexpected(-1);
  if (!::SetHandleInformation(read_raw, HANDLE_FLAG_INHERIT, 0)) {
    ::CloseHandle(read_raw);
    ::CloseHandle(write_raw);
    return std::unexpected(-1);
  }
  UniqueFd read_fd(::_open_osfhandle(reinterpret_cast<intptr_t>(read_raw), _O_RDONLY));

  const HANDLE devnull = ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE | FILE_SHARE_READ, &sa,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
  si.hStdOutput = write_raw;
  si.hStdError = devnull != INVALID_HANDLE_VALUE ? devnull : write_raw;

  PROCESS_INFORMATION pi{};
  std::wstring cmdline = win_build_command_line(args);
  const std::wstring wcwd = cwd.empty() ? std::wstring() : utf8_to_wide(cwd);
  const BOOL ok = ::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                   cwd.empty() ? nullptr : wcwd.c_str(), &si, &pi);
  ::CloseHandle(write_raw);
  if (devnull != INVALID_HANDLE_VALUE) ::CloseHandle(devnull);
  if (!ok) return std::unexpected(-1);
  ::CloseHandle(pi.hThread);

  std::string out;
  char buf[4096];
  for (;;) {
    const int n = ::_read(read_fd.get(), buf, sizeof(buf));
    if (n <= 0) break;
    out.append(buf, static_cast<std::size_t>(n));
  }
  read_fd.reset();

  ::WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD exit_code = 1;
  ::GetExitCodeProcess(pi.hProcess, &exit_code);
  ::CloseHandle(pi.hProcess);
  if (exit_code != 0) return std::unexpected(static_cast<int>(exit_code));
  return out;
#else
  int pipefd[2];
  if (::pipe(pipefd) != 0) return std::unexpected(-1);
  UniqueFd read_fd(pipefd[0]);
  UniqueFd write_fd(pipefd[1]);

  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) return std::unexpected(-1);

  if (pid == 0) {
    ::close(read_fd.get());
    ::dup2(write_fd.get(), STDOUT_FILENO);
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
    ::close(write_fd.get());
    if (!cwd.empty()) ::chdir(cwd.c_str());
    ::execvp(argv[0], argv.data());
    _exit(127);
  }

  write_fd.reset();
  std::string out;
  std::array<char, 4096> buf{};
  for (;;) {
    const ssize_t n = ::read(read_fd.get(), buf.data(), buf.size());
    if (n <= 0) break;
    out.append(buf.data(), static_cast<std::size_t>(n));
  }
  int status = 0;
  ::waitpid(pid, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    return std::unexpected(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
  }
  return out;
#endif
}

// Runs argv to completion without capturing output (child shares the parent's stdio).
// Returns true iff the process launched and exited with status 0.
[[nodiscard]] inline bool run_argv_wait(const std::vector<std::string>& args) {
  if (args.empty()) return false;
#if defined(_WIN32)
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  std::wstring cmdline = win_build_command_line(args);
  const BOOL ok =
      ::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
  if (!ok) return false;
  ::CloseHandle(pi.hThread);
  ::WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD exit_code = 1;
  ::GetExitCodeProcess(pi.hProcess, &exit_code);
  ::CloseHandle(pi.hProcess);
  return exit_code == 0;
#else
  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) return false;
  if (pid == 0) {
    ::execvp(argv[0], argv.data());
    ::_exit(127);
  }
  int status = 0;
  return ::waitpid(pid, &status, 0) > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}
