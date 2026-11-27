#pragma once
#include <cstdint>
struct AudioInputMetadata {
    int64_t end_us = 0;
    uint32_t sequence = 0;
    bool valid = false;
};
struct AudioIngressDiagnostics {
    uint32_t accepted = 0, dropped = 0, expired = 0, rejected = 0, flushed = 0;
    uint32_t fetch_waits = 0, discarded_inactive = 0, discarded_warmup = 0;
    uint32_t depth = 0, high_water = 0, discontinuities = 0, max_age_us = 0;
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    // AFE fetch policy (credit-driven): feeds accepted/rejected, fetch calls, frames, timeouts,
    // NULL results, discarded frames, invalidated credits, rate-limited warnings.
    uint32_t fetch_feeds = 0, fetch_rejects = 0, fetch_attempts = 0, fetch_results = 0;
    uint32_t fetch_timeouts = 0, fetch_errors = 0, fetch_stale = 0, fetch_invalidated = 0;
    uint32_t fetch_warnings = 0;
#endif
};
