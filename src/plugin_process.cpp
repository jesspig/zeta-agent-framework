#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <type_traits>
#include <zeta/agent_framework/isolated_plugin.hpp>
#include <zeta/runtime/json.hpp>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace zeta::agent_framework {
namespace {
using namespace std::chrono_literals;
[[noreturn]] void unavailable() {
  throw PluginEvaluationError("PLUGIN_WORKER_UNAVAILABLE");
}

#ifdef _WIN32
struct Handle {
  HANDLE value = nullptr;
  Handle() = default;
  Handle(const Handle&) = delete;
  ~Handle() {
    if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
  }
};
struct Child {
  Handle process, input, output;
  void launch(const std::filesystem::path& path, const WorkerEnvironment& env,
              const std::string& heap) {
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle in, out, err;
    err.value =
        CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &security, OPEN_EXISTING, 0, nullptr);
    if (err.value == INVALID_HANDLE_VALUE ||
        !CreatePipe(&in.value, &input.value, &security, 0) ||
        !CreatePipe(&output.value, &out.value, &security, 0) ||
        !SetHandleInformation(input.value, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(output.value, HANDLE_FLAG_INHERIT, 0))
      unavailable();
    STARTUPINFOEXW info{};
    info.StartupInfo.cb = sizeof(info);
    info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    info.StartupInfo.hStdInput = in.value;
    info.StartupInfo.hStdOutput = out.value;
    info.StartupInfo.hStdError = err.value;
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<unsigned char> buffer(bytes);
    info.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
    if (!InitializeProcThreadAttributeList(info.lpAttributeList, 1, 0, &bytes))
      unavailable();
    std::unique_ptr<std::remove_pointer_t<LPPROC_THREAD_ATTRIBUTE_LIST>,
                    decltype(&DeleteProcThreadAttributeList)>
        attributes(info.lpAttributeList, DeleteProcThreadAttributeList);
    HANDLE allowed[] = {in.value, out.value, err.value};
    if (!UpdateProcThreadAttribute(attributes.get(), 0,
                                   PROC_THREAD_ATTRIBUTE_HANDLE_LIST, allowed,
                                   sizeof(allowed), nullptr, nullptr))
      unavailable();
    std::wstring block;
    for (auto& [key, value] : env) {
      auto entry = key + "=" + value;
      auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                        entry.c_str(), -1, nullptr, 0);
      if (!length) unavailable();
      auto offset = block.size();
      block.resize(offset + length);
      if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, entry.c_str(), -1,
                               block.data() + offset, length))
        unavailable();
    }
    block.push_back(0);
    auto command =
        L"\"" + path.native() + L"\" " + std::wstring(heap.begin(), heap.end());
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, TRUE,
                        EXTENDED_STARTUPINFO_PRESENT |
                            CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
                        block.data(), nullptr, &info.StartupInfo, &pi))
      unavailable();
    process.value = pi.hProcess;
    CloseHandle(pi.hThread);
  }
  bool stop(size_t grace) {
    if (!process.value) return true;
    TerminateProcess(process.value, 1);
    return WaitForSingleObject(process.value,
                               static_cast<DWORD>(std::min<size_t>(
                                   grace, INFINITE - 1))) == WAIT_OBJECT_0;
  }
  int receive(char* data, int size) {
    DWORD count = 0;
    if (!PeekNamedPipe(output.value, nullptr, 0, nullptr, &count, nullptr))
      return -1;
    if (!count)
      return WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT ? 0 : -1;
    if (!ReadFile(output.value, data, std::min<DWORD>(count, size), &count,
                  nullptr))
      return -1;
    return static_cast<int>(count);
  }
  bool send(std::string_view data) {
    while (!data.empty()) {
      DWORD count = 0;
      if (!WriteFile(input.value, data.data(),
                     static_cast<DWORD>(std::min<size_t>(data.size(), 4096)),
                     &count, nullptr) ||
          !count)
        return false;
      data.remove_prefix(count);
    }
    return true;
  }
};
#else
struct Child {
  int channel = -1;
  pid_t pid = -1;
  ~Child() {
    if (channel >= 0) close(channel);
  }
  void launch(const std::filesystem::path& path, const WorkerEnvironment& env,
              const std::string& heap) {
    std::vector<std::string> entries;
    for (auto& [key, value] : env) entries.push_back(key + "=" + value);
    std::vector<char*> vars;
    for (auto& entry : entries) vars.push_back(entry.data());
    vars.push_back(nullptr);
    char* args[] = {const_cast<char*>(path.c_str()),
                    const_cast<char*>(heap.c_str()), nullptr};
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends)) unavailable();
    channel = ends[0];
    struct Peer {
      int fd;
      ~Peer() { close(fd); }
    } peer{ends[1]};
    if (channel <= STDERR_FILENO || peer.fd <= STDERR_FILENO ||
        fcntl(channel, F_SETFD, FD_CLOEXEC) ||
        fcntl(peer.fd, F_SETFD, FD_CLOEXEC))
      unavailable();
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) unavailable();
    bool failed =
        posix_spawn_file_actions_adddup2(&actions, peer.fd, STDIN_FILENO) ||
        posix_spawn_file_actions_adddup2(&actions, peer.fd, STDOUT_FILENO) ||
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                         O_WRONLY, 0) ||
        posix_spawn(&pid, path.c_str(), &actions, nullptr, args, vars.data());
    posix_spawn_file_actions_destroy(&actions);
    if (failed) {
      pid = -1;
      unavailable();
    }
  }
  bool stop(size_t) {
    if (pid <= 0) return true;
    shutdown(channel, SHUT_RDWR);
    kill(pid, SIGKILL);
    int status;
    pid_t done;
    do {
      done = waitpid(pid, &status, 0);
    } while (done < 0 && errno == EINTR);
    return done == pid;
  }
  int receive(char* data, int size) {
    auto n = recv(channel, data, size, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    return n > 0 ? static_cast<int>(n) : -1;
  }
  bool send(std::string_view data) {
    while (!data.empty()) {
      auto n = ::send(channel, data.data(), data.size(), MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      data.remove_prefix(n);
    }
    return true;
  }
};
#endif

std::string request_id(std::string_view line) {
  auto parsed = runtime::parse_json(line);
  if (!parsed.ok()) return {};
  auto id = parsed.value->find("id");
  if (!id) return "init";
  return id->is_string() ? *id->as_string() : "";
}

struct Transport {
  Child child;
  std::mutex mutex;
  std::condition_variable ready;
  std::map<std::string, WorkerReply> pending;
  std::deque<std::string> writes;
  std::thread io;
  bool closed = false, stopped = false;
  ~Transport() { stop(200); }

  void fail(std::string reason) {
    std::map<std::string, WorkerReply> failed;
    {
      std::lock_guard lock(mutex);
      closed = true;
      failed.swap(pending);
      ready.notify_one();
    }
    for (auto& [id, reply] : failed) reply(reason);
  }
  bool stop(size_t grace) {
    if (stopped) return true;
    stopped = true;
    fail({});
    bool done = child.stop(grace);
    if (io.joinable()) io.join();
    return done;
  }
  void queue(std::string line, WorkerReply reply) {
    auto id = request_id(line);
    std::lock_guard lock(mutex);
    if (closed) {
      reply("PLUGIN_WORKER_EXITED");
      return;
    }
    if (id.empty() || pending.contains(id)) {
      reply({});
      return;
    }
    pending.emplace(id, std::move(reply));
    writes.push_back(std::move(line));
    ready.notify_one();
  }
  bool deliver(std::string line) {
    auto id = request_id(line);
    WorkerReply reply;
    {
      std::lock_guard lock(mutex);
      auto found = pending.find(id);
      if (found == pending.end()) return false;
      reply = std::move(found->second);
      pending.erase(found);
    }
    reply(std::move(line));
    return true;
  }
  void run(size_t max_bytes) {
    std::string line;
    for (;;) {
      std::string write;
      {
        std::unique_lock lock(mutex);
        ready.wait(lock, [&] { return closed || !pending.empty(); });
        if (closed) return;
        if (!writes.empty()) {
          write = std::move(writes.front());
          writes.pop_front();
        }
      }
      if (!write.empty() && !child.send(write))
        return fail("PLUGIN_WORKER_EXITED");
      char bytes[4096];
      int n = child.receive(bytes, sizeof(bytes));
      if (n < 0) return fail("PLUGIN_WORKER_EXITED");
      if (!n) std::this_thread::sleep_for(1ms);
      for (int i = 0; i < n; ++i) {
        if (bytes[i] != '\n') {
          if (line.size() >= max_bytes) return fail("PLUGIN_OUTPUT_LIMIT");
          line.push_back(bytes[i]);
          continue;
        }
        if (!deliver(std::move(line))) return fail("invalid");
        line.clear();
      }
    }
  }
};
}  // namespace

std::function<PluginWorker(const WorkerConfig&)> plugin_process_launcher(
    std::filesystem::path executable) {
  return [path = std::move(executable)](const WorkerConfig& config) {
    if (!config.trusted)
      throw PluginEvaluationError("PLUGIN_UNTRUSTED_EVALUATION_DENIED");
    if (!path.is_absolute() ||
        path.native().find(std::filesystem::path::value_type{}) !=
            std::string::npos)
      unavailable();
    for (auto& [key, value] : config.env)
      if (key.empty() || key.find('=') != std::string::npos ||
          key.find('\0') != std::string::npos ||
          value.find('\0') != std::string::npos)
        unavailable();
    auto port = std::make_shared<Transport>();
    port->child.launch(
        path, config.env,
        "--max-old-space-size=" + std::to_string(config.max_old_space_mb));
    port->io = std::thread([p = port.get(), limit = config.max_output_bytes] {
      try {
        p->run(limit);
      } catch (...) {
        p->fail({});
      }
    });
    return PluginWorker{[port](std::string line, WorkerReply reply) {
                          port->queue(std::move(line), std::move(reply));
                        },
                        [port](size_t grace) { return port->stop(grace); },
                        true};
  };
}
}  // namespace zeta::agent_framework
