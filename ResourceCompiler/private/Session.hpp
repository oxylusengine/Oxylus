#pragma once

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

  mutable std::shared_mutex import_defaults_mutex = {};
  rc::ImportDefaults import_defaults = {};

  Slang::ComPtr<slang::IGlobalSession> slang_global_session = {};

  std::vector<rc::ShaderCompileRequest> shader_requests = {};
  AssetFile asset_file = {};

  JobManager job_manager = {};
};
} // namespace ox
