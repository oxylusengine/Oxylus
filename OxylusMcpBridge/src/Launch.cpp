#include "Launch.hpp"

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#ifdef OX_PLATFORM_WINDOWS
  #include <windows.h>
#else
  #include <fcntl.h>
  #include <unistd.h>
  #ifdef OX_PLATFORM_MACOSX
    #include <mach-o/dyld.h>
  #endif
#endif

namespace ox {
constexpr static i32 LAUNCH_WAIT_SECONDS = 180;

static auto self_directory(const c8* argv0) -> std::filesystem::path {
  std::error_code error;
#if defined(OX_PLATFORM_WINDOWS)
  std::wstring buffer(32768, L'\0');
  const auto length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
  if (length > 0) {
    buffer.resize(length);

    return std::filesystem::path(buffer).parent_path();
  }
#elif defined(OX_PLATFORM_MACOSX)
  u32 size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buffer(size, '\0');
  if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
    return std::filesystem::weakly_canonical(buffer.c_str(), error).parent_path();
  }
#else
  const auto exe = std::filesystem::read_symlink("/proc/self/exe", error);
  if (!error) {
    return exe.parent_path();
  }
#endif

  return std::filesystem::absolute(argv0, error).parent_path();
}

static auto editor_executable(const std::filesystem::path& directory) -> std::filesystem::path {
#ifdef OX_PLATFORM_WINDOWS
  return directory / "OxylusEditor.exe";
#else
  return directory / "OxylusEditor";
#endif
}

static auto find_project_file(std::string_view project) -> option<std::filesystem::path> {
  std::error_code error;
  const auto path = std::filesystem::path(project);
  if (path.extension() == ".oxproj") {
    return path;
  }

  if (!std::filesystem::is_directory(path, error)) {
    return nullopt;
  }

  for (const auto& entry : std::filesystem::directory_iterator(path, error)) {
    if (entry.is_regular_file(error) && entry.path().extension() == ".oxproj") {
      return entry.path();
    }
  }

  return nullopt;
}

static auto editor_arguments(const Options& options) -> std::vector<std::string> {
  std::error_code error;
  std::vector<std::string> arguments;
  if (!options.project.empty()) {
    const auto project_file = find_project_file(options.project);
    if (project_file.has_value()) {
      arguments.emplace_back("--project");
      arguments.emplace_back(std::filesystem::absolute(*project_file, error).string());
    } else {
      log_line("no .oxproj found at " + options.project + ", starting the editor without a project");
    }
  }

  if (options.port != 0) {
    arguments.emplace_back("--mcp-port");
    arguments.emplace_back(std::to_string(options.port));
  }

  return arguments;
}

static auto spawn_detached(
  const std::filesystem::path& executable, std::span<const std::string> arguments, const std::filesystem::path& cwd
) -> bool {
#ifdef OX_PLATFORM_WINDOWS
  std::wstring command = L"\"" + executable.wstring() + L"\"";
  for (const auto& argument : arguments) {
    command += L" \"" + std::filesystem::path(argument).wstring() + L"\"";
  }

  STARTUPINFOW startup = {};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process = {};
  const auto is_started = CreateProcessW(
    executable.c_str(),
    command.data(),
    nullptr,
    nullptr,
    FALSE,
    DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
    nullptr,
    cwd.c_str(),
    &startup,
    &process
  );
  if (!is_started) {
    return false;
  }

  CloseHandle(process.hProcess);
  CloseHandle(process.hThread);

  return true;
#else
  const auto executable_text = executable.string();
  const auto cwd_text = cwd.string();
  std::vector<c8*> argv;
  std::vector<std::string> storage = {executable_text};
  storage.insert(storage.end(), arguments.begin(), arguments.end());
  for (auto& text : storage) {
    argv.push_back(text.data());
  }

  argv.push_back(nullptr);

  const auto pid = fork();
  if (pid < 0) {
    return false;
  }

  if (pid == 0) {
    setsid();
    if (chdir(cwd_text.c_str()) != 0) {
      _exit(127);
    }

    const auto null_fd = open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
      dup2(null_fd, STDIN_FILENO);
      dup2(null_fd, STDOUT_FILENO);
      dup2(null_fd, STDERR_FILENO);
    }

    execv(executable_text.c_str(), argv.data());
    _exit(127);
  }

  return true;
#endif
}

static auto wait_for_editor(const Options& options, Endpoint& endpoint) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(LAUNCH_WAIT_SECONDS);
  while (std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    const auto resolved = resolve_endpoint(options);
    if (resolved.has_value() && is_reachable(*resolved, options)) {
      endpoint = *resolved;
      log_line("the editor is listening at " + endpoint.url);

      return true;
    }
  }

  log_line("the editor did not start listening within " + std::to_string(LAUNCH_WAIT_SECONDS) + " s");

  return false;
}

auto launch_editor(const Options& options, const c8* argv0, Endpoint& endpoint) -> bool {
  const auto directory = self_directory(argv0);
  const auto editor = editor_executable(directory);

  std::error_code error;
  if (!std::filesystem::is_regular_file(editor, error)) {
    log_line("cannot launch, " + editor.string() + " does not exist");

    return false;
  }

  const auto arguments = editor_arguments(options);

  log_line("starting " + editor.string());
  if (!spawn_detached(editor, arguments, directory)) {
    log_line("could not start the editor");

    return false;
  }

  return wait_for_editor(options, endpoint);
}
} // namespace ox
