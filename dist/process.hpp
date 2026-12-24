#pragma once
// A child process whose output is read line by line. It ends with this object and with
// the process that started it. Callers wait for what a child says or for its end, never
// for a time.

#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <signal.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace uo::dist {

class Process {
 public:
  Process(const std::string& program, const std::vector<std::string>& args) {
#if defined(_WIN32)
    SECURITY_ATTRIBUTES inherit{};
    inherit.nLength = sizeof(inherit);
    inherit.bInheritHandle = TRUE;
    HANDLE write = nullptr;
    if (!::CreatePipe(&pipe_, &write, &inherit, 0)) throw std::runtime_error("no pipe");
    ::SetHandleInformation(pipe_, HANDLE_FLAG_INHERIT, 0);
    std::string cmd = "\"" + program + "\"";
    for (const auto& a : args) cmd += " \"" + a + "\"";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write;
    si.hStdError = write;
    PROCESS_INFORMATION pi{};
    const BOOL started = ::CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                                          nullptr, nullptr, &si, &pi);
    ::CloseHandle(write);
    if (!started) { ::CloseHandle(pipe_); throw std::runtime_error("cannot start " + program); }
    ::AssignProcessToJobObject(job(), pi.hProcess);
    ::ResumeThread(pi.hThread);
    ::CloseHandle(pi.hThread);
    process_ = pi.hProcess;
#else
    int ends[2];
    if (::pipe(ends) != 0) throw std::runtime_error("no pipe");
    pid_ = ::fork();
    if (pid_ == 0) {
      ::dup2(ends[1], 1); ::dup2(ends[1], 2); ::close(ends[0]); ::close(ends[1]);
      std::vector<char*> argv{const_cast<char*>(program.c_str())};
      for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
      argv.push_back(nullptr);
      ::execv(program.c_str(), argv.data());
      ::_exit(127);
    }
    ::close(ends[1]);
    pipe_ = ends[0];
    if (pid_ < 0) { ::close(pipe_); throw std::runtime_error("cannot start " + program); }
#endif
  }
  ~Process() {
    kill();
#if defined(_WIN32)
    ::CloseHandle(pipe_); ::CloseHandle(process_);
#else
    ::close(pipe_);
#endif
  }
  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;

  // What follows `prefix` on the next line that starts with it; throws when the process
  // ends without such a line.
  std::string line(const std::string& prefix) {
    std::string out;
    for (char c; read(c);) {
      if (c != '\n') { if (c != '\r') out += c; continue; }
      if (out.rfind(prefix, 0) == 0) return out.substr(prefix.size());
      out.clear();
    }
    throw std::runtime_error("a process ended before it said \"" + prefix + "\"");
  }
  // Ends the process at once, as a crash would.
  void kill() {
#if defined(_WIN32)
    ::TerminateProcess(process_, 1);
#else
    if (!ended_) ::kill(pid_, SIGKILL);
#endif
    wait();
  }
  // Waits for the end of the process and returns its exit code.
  int wait() {
#if defined(_WIN32)
    DWORD code = 0;
    ::WaitForSingleObject(process_, INFINITE);
    ::GetExitCodeProcess(process_, &code);
    return static_cast<int>(code);
#else
    if (!ended_) {
      int status = 0;
      ::waitpid(pid_, &status, 0);
      ended_ = true;
      code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
    return code_;
#endif
  }

 private:
#if defined(_WIN32)
  bool read(char& c) { DWORD n = 0; return ::ReadFile(pipe_, &c, 1, &n, nullptr) && n == 1; }
  static HANDLE job() {
    static const HANDLE j = [] {
      const HANDLE h = ::CreateJobObjectA(nullptr, nullptr);
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
      limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      ::SetInformationJobObject(h, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
      return h;
    }();
    return j;
  }
  HANDLE process_ = nullptr;
  HANDLE pipe_ = nullptr;
#else
  bool read(char& c) { return ::read(pipe_, &c, 1) == 1; }
  pid_t pid_ = -1;
  int pipe_ = -1;
  bool ended_ = false;
  int code_ = 0;
#endif
};

}  // namespace uo::dist
