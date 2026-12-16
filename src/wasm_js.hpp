// SPDX-License-Identifier: MIT
// The native half of the page's WebAssembly object (the other half is in prelude.js).
#pragma once

#include <quickjs.h>

#include <functional>
#include <memory>

namespace lwv {

class WasmPage;

// Adds native.wasm for a new document. What the page instantiates lives until wasm_end(), which must come
// before its context is freed; code still running then traps when it gets control back.
std::shared_ptr<WasmPage> wasm_begin(JSContext *ctx, JSValueConst native, std::function<bool()> keep_running);
void wasm_end(const std::shared_ptr<WasmPage> &page);

}  // namespace lwv
