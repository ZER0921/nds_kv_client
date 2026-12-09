/**
 * MIT License
 *
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace NDS {

// Test-only extensions of the in-memory libndskv implementation. They are NOT part of the
// libndskv API declared in nds_interface.h: production code must not depend on them, so that
// the same client code links against either this backend or the real libndskv.so.
namespace memory {

// Drops every stored block and the registered memory regions, and restores the default
// configuration. Call it between tests to get a clean slate.
void Reset();

// Number of blocks currently stored, across all namespaces.
std::size_t BlockCount();

// Effective value (slot) size for `nsid`, honouring per-namespace overrides loaded from
// nds_wrapper.conf.
std::size_t ValueSize(std::uint32_t nsid);

}  // namespace memory
}  // namespace NDS
