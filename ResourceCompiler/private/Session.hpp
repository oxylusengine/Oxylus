#pragma once

#include <atomic>
#include <shared_mutex>
#include <slang-com-ptr.h>
#include <string>

#include "Asset/AssetFile.hpp"
#include "Core/JobManager.hpp"
#include "ResourceCompiler.hpp"

namespace ox {
template <>
struct Handle<rc::Session>::Impl {
  u16 version = 1;
  std::shared_mutex messages_mutex = {};
  std::vector<std::string> errors = {};
  std::vector<std::string> messages = {};

  Slang::ComPtr<slang::IGlobalSession> slang_global_session = {};

  std::vector<rc::ShaderCompileRequest> shader_requests = {};
  AssetFile asset_file = {};

  JobManager job_manager = {};

  // the memory a model cook may keep in flight, and what its meshes and texture conversions hold right now. Shared by
  // every cook of the session, so models cooked side by side stay inside one budget
  u64 memory_budget = 0;
  std::atomic<u64> cook_bytes_in_flight = 0;
};
} // namespace ox
