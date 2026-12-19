#include "Process.h"

#include <cstdlib>
#include <sstream>

#if defined(_WIN32)
#include <windows.h>

#include <thread>
#else
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
extern char** environ;
#endif

namespace octarine::shaderc {
namespace {

bool IsExecutableFile(const std::filesystem::path& p) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(p, ec)) return false;
#if defined(_WIN32)
  return true;
#else
  return ::access(p.c_str(), X_OK) == 0;
#endif
}

std::optional<std::filesystem::path> ProbeInDir(const std::filesystem::path& dir, const std::string& name) {
  const auto direct = dir / name;
  if (IsExecutableFile(direct)) return direct;
#if defined(_WIN32)
  const auto exe = dir / (name + ".exe");
  if (IsExecutableFile(exe)) return exe;
#endif
  return std::nullopt;
}

std::vector<std::filesystem::path> SplitPathEnv(const char* raw) {
  std::vector<std::filesystem::path> dirs;
  if (raw == nullptr || raw[0] == '\0') return dirs;
#if defined(_WIN32)
  constexpr char kSep = ';';
#else
  constexpr char kSep = ':';
#endif
  std::stringstream ss(raw);
  std::string item;
  while (std::getline(ss, item, kSep)) {
    if (!item.empty()) dirs.emplace_back(item);
  }
  return dirs;
}

#if !defined(_WIN32)
void DrainPipesConcurrently(const int outFd, const int errFd, std::string& outText, std::string& errText) {
  struct pollfd fds[2]{};
  fds[0].fd = outFd;
  fds[0].events = POLLIN;
  fds[1].fd = errFd;
  fds[1].events = POLLIN;
  int openCount = 2;
  char buf[4096];

  while (openCount > 0) {
    const int rc = ::poll(fds, 2, -1);
    if (rc < 0) {
      if (errno == EINTR) continue;
      break;
    }
    for (int i = 0; i < 2; ++i) {
      if (fds[i].fd < 0) continue;
      if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        const ssize_t n = ::read(fds[i].fd, buf, sizeof(buf));
        if (n > 0) {
          (i == 0 ? outText : errText).append(buf, static_cast<std::size_t>(n));
        } else {
          fds[i].fd = -1;
          --openCount;
        }
      }
    }
  }
}
#else
std::wstring QuoteWinArg(const std::string& arg) {
  const int needed = MultiByteToWideChar(CP_UTF8, 0, arg.c_str(), static_cast<int>(arg.size()), nullptr, 0);
  std::wstring w(static_cast<std::size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, arg.c_str(), static_cast<int>(arg.size()), w.data(), needed);
  if (!w.empty() && w.find_first_of(L" \t\"") == std::wstring::npos) return w;
  std::wstring out = L"\"";
  for (std::size_t i = 0; i < w.size(); ++i) {
    std::size_t bs = 0;
    while (i < w.size() && w[i] == L'\\') {
      ++bs;
      ++i;
    }
    if (i == w.size()) {
      out.append(bs * 2, L'\\');
    } else if (w[i] == L'"') {
      out.append(bs * 2 + 1, L'\\');
      out.push_back(L'"');
    } else {
      out.append(bs, L'\\');
      out.push_back(w[i]);
    }
  }
  out.push_back(L'"');
  return out;
}

std::string ReadAllHandle(HANDLE h) {
  std::string out;
  char buf[4096];
  DWORD readBytes = 0;
  while (ReadFile(h, buf, sizeof(buf), &readBytes, nullptr) && readBytes > 0) {
    out.append(buf, static_cast<std::size_t>(readBytes));
  }
  return out;
}
#endif

}  // namespace

std::optional<std::filesystem::path> FindToolExecutable(const std::string& name,
                                                        const std::vector<std::filesystem::path>& extraDirs) {
  for (const auto& dir : extraDirs) {
    if (auto found = ProbeInDir(dir, name)) return found;
  }
  if (const char* envDir = std::getenv("OCTARINE_SHADER_TOOLS_DIR")) {
    if (auto found = ProbeInDir(envDir, name)) return found;
    if (auto found = ProbeInDir(std::filesystem::path(envDir) / "bin", name)) return found;
  }
#if defined(_WIN32)
  if (const char* home = std::getenv("USERPROFILE")) {
#else
  if (const char* home = std::getenv("HOME")) {
#endif
    const auto cacheDir = std::filesystem::path(home) / ".cache" / "octarine" / "shader-tools";
    if (auto found = ProbeInDir(cacheDir / "bin", name)) return found;
    if (auto found = ProbeInDir(cacheDir, name)) return found;
  }
  if (const char* vulkanSdk = std::getenv("VULKAN_SDK")) {
    if (auto found = ProbeInDir(std::filesystem::path(vulkanSdk) / "bin", name)) return found;
  }
  for (const auto& dir : SplitPathEnv(std::getenv("PATH"))) {
    if (auto found = ProbeInDir(dir, name)) return found;
  }
  return std::nullopt;
}

ProcessResult RunProcess(const std::vector<std::string>& args) {
  ProcessResult res{};
  if (args.empty()) {
    res.stderrText = "RunProcess: empty argument list";
    return res;
  }

#if !defined(_WIN32)
  int outPipe[2] = {-1, -1};
  int errPipe[2] = {-1, -1};
  if (::pipe(outPipe) != 0 || ::pipe(errPipe) != 0) {
    if (outPipe[0] != -1) {
      ::close(outPipe[0]);
      ::close(outPipe[1]);
    }
    res.stderrText = "RunProcess: pipe() failed";
    return res;
  }

  posix_spawn_file_actions_t actions{};
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, outPipe[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&actions, errPipe[1], STDERR_FILENO);
  posix_spawn_file_actions_addclose(&actions, outPipe[0]);
  posix_spawn_file_actions_addclose(&actions, outPipe[1]);
  posix_spawn_file_actions_addclose(&actions, errPipe[0]);
  posix_spawn_file_actions_addclose(&actions, errPipe[1]);

  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);

  pid_t pid = -1;
  const int spawnRc = ::posix_spawn(&pid, args[0].c_str(), &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  ::close(outPipe[1]);
  ::close(errPipe[1]);

  if (spawnRc != 0) {
    ::close(outPipe[0]);
    ::close(errPipe[0]);
    res.stderrText = "RunProcess: failed to spawn '" + args[0] + "'";
    return res;
  }

  DrainPipesConcurrently(outPipe[0], errPipe[0], res.stdoutText, res.stderrText);
  ::close(outPipe[0]);
  ::close(errPipe[0]);

  int status = 0;
  if (::waitpid(pid, &status, 0) >= 0) {
    res.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  }
  return res;
#else
  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE outRead = nullptr;
  HANDLE outWrite = nullptr;
  HANDLE errRead = nullptr;
  HANDLE errWrite = nullptr;
  if (!CreatePipe(&outRead, &outWrite, &sa, 0) || !CreatePipe(&errRead, &errWrite, &sa, 0)) {
    res.stderrText = "RunProcess: CreatePipe failed";
    return res;
  }
  SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

  std::wstring cmdLine;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (i > 0) cmdLine.push_back(L' ');
    cmdLine += QuoteWinArg(args[i]);
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = outWrite;
  si.hStdError = errWrite;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
  CloseHandle(outWrite);
  CloseHandle(errWrite);
  if (!ok) {
    CloseHandle(outRead);
    CloseHandle(errRead);
    res.stderrText = "RunProcess: CreateProcessW failed for '" + args[0] + "'";
    return res;
  }

  std::thread errThread([&]() { res.stderrText = ReadAllHandle(errRead); });
  res.stdoutText = ReadAllHandle(outRead);
  errThread.join();
  CloseHandle(outRead);
  CloseHandle(errRead);
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  res.exitCode = static_cast<int>(code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return res;
#endif
}

}  // namespace octarine::shaderc
