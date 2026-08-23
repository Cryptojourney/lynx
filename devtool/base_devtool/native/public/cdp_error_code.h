// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef DEVTOOL_BASE_DEVTOOL_NATIVE_PUBLIC_CDP_ERROR_CODE_H_
#define DEVTOOL_BASE_DEVTOOL_NATIVE_PUBLIC_CDP_ERROR_CODE_H_

#include <cstdint>

namespace lynx {
namespace devtool {

enum class CDPErrorCode : int32_t {
  kParseError = -32700,
  kInvalidRequest = -32600,
  kMethodNotFound = -32601,
  kInvalidParams = -32602,
  kInternalError = -32603,
  kServerError = -32000,
  kSessionNotFound = -32001,
};

}  // namespace devtool
}  // namespace lynx

#endif  // DEVTOOL_BASE_DEVTOOL_NATIVE_PUBLIC_CDP_ERROR_CODE_H_
