#pragma once

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <array>
#include <cstddef>
#include <cstdio>
#include <expected>
#include <memory>
#include <string>
#include <utility>
#include <vector>

struct PipeDeleter {
  void operator()(std::FILE* f) const noexcept {
    if (f) ::pclose(f);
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
    if (fd_ >= 0) ::close(fd_);
    fd_ = new_fd;
  }

 private:
  int fd_ = -1;
};

[[nodiscard]] inline std::expected<std::string, int> run_shell_capture(const std::string& cmd) {
  UniquePipe pipe(::popen(cmd.c_str(), "r"));
  if (!pipe) return std::unexpected(-1);
  std::string out;
  std::array<char, 1024> buf{};
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe.get()) != nullptr) {
    out.append(buf.data());
  }
  const int rc = ::pclose(pipe.release());
  if (rc != 0) return std::unexpected(rc);
  return out;
}

[[nodiscard]] inline std::expected<std::string, int> run_argv_capture(const std::vector<std::string>& args,
                                                                      const std::string& cwd = "") {
  if (args.empty()) return std::unexpected(-1);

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
}
