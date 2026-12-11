/*
 * Copyright (C) 2026 Filip Pizlo. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY FILIP PIZLO ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL FILIP PIZLO OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include <cmath>
#include <cstdlib>
#include <optional>

#include <wtf/Seconds.h>

namespace WebKit {

// Fil-C: this port runs JavaScriptCore's C_LOOP interpreter (no JIT), so a
// legitimate JavaScript task - a React boot, a heavy timeline page like
// x.com/home - can keep the main thread inside a single interpreter call for
// tens of seconds or even minutes.  WebKit's hardcoded responsiveness
// watchdogs (the UI process's ResponsivenessTimer and the auxiliary
// processes' exit watchdogs) assume a JIT-compiled engine whose main thread
// reacts within milliseconds; under C_LOOP they turn long-but-healthy
// stalls into false-positive kills (unresponsive flagging, forced
// termination, and the post-close g_error()/G_BREAKPOINT crash).
//
// WEBKIT_RESPONSIVENESS_TIMEOUT_SECS overrides all of those timeouts with
// one value, in seconds: the UI process waits that long before flagging an
// auxiliary process unresponsive, and an auxiliary process whose connection
// to the UI process closed waits that long for its main thread to exit
// before forcing an exit.  When unset (or not a valid positive number), the
// upstream defaults apply, so only deployments that ask for it get the
// loosened behavior.
inline std::optional<Seconds> environmentResponsivenessTimeout()
{
    if (const char* value = getenv("WEBKIT_RESPONSIVENESS_TIMEOUT_SECS")) {
        char* end = nullptr;
        double parsed = strtod(value, &end);
        if (end != value && *end == '\0' && std::isfinite(parsed) && parsed > 0)
            return Seconds { parsed };
    }
    return std::nullopt;
}

} // namespace WebKit
