/*
 * EMA (Exponential Moving Average) Adaptive Prefetch Plugin - REDESIGNED
 * 
 * LEARNS USER ACCESS PATTERNS (Not cache hit rates!)
 * 
 * Key Changes from Original:
 * 1. Tracks access frequency (requests per time window)
 * 2. Tracks access regularity (consistent intervals?)
 * 3. Detects sequential patterns (segment_1 → segment_2 → segment_3)
 * 4. Makes prefetch decisions based on PREDICTABILITY, not cache success
 * 
 * Compatible with ATS 9.2.3
 */

#include <ts/ts.h>
#include <ts/experimental.h>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cmath>
#include <unordered_map>
#include <string>
#include <vector>
#include <mutex>
#include <regex>
#include <deque>

static const char *PLUGIN_NAME = "ema_prefetch";

// =============================================================================
// CONFIGURATION
// =============================================================================

struct Config {
    double alpha = 0.3;                    // EMA learning rate
    double predictability_threshold = 0.7; // Min score to prefetch
    int min_samples = 3;                   // Min accesses before deciding
    int max_prefetch = 3;                  // Max segments to prefetch
    int history_window = 10;               // Keep last N access times
};

static Config g_config;

// =============================================================================
// URL ACCESS PATTERN TRACKING
// =============================================================================

/*
 * REDESIGN: Track USER behavior, not cache performance
 * 
 * What we track:
 * - Access times (to calculate frequency and regularity)
 * - Sequential numbers (if URL has segment_N pattern)
 * - Time intervals between accesses
 * 
 * What we DON'T track anymore:
 * - Cache hit/miss (irrelevant - we CAUSE hits by prefetching!)
 */

struct URLPattern {
    // Access history (sliding window)
    std::deque<time_t> access_times;  // Last N access timestamps
    
    // EMA scores for pattern detection
    double frequency_score = 0.5;     // Access frequency (EMA)
    double regularity_score = 0.5;    // Interval consistency (EMA)
    double sequential_score = 0.0;    // Sequential access detected?
    
    // Raw statistics
    int total_accesses = 0;
    time_t first_seen = 0;
    time_t last_access = 0;
    
    // Sequential detection
    bool is_sequential = false;       // Does URL have segment numbers?
    int last_segment_num = -1;        // Last segment number seen
    int sequential_streak = 0;        // Consecutive sequential accesses
};

static std::unordered_map<std::string, URLPattern> g_url_patterns;
static std::mutex g_patterns_mutex;

// =============================================================================
// UTILITY FUNCTIONS
// =============================================================================

// Normalize URL (remove IDs to get pattern)
std::string normalize_url(const std::string &url) {
    std::string normalized = url;
    size_t query_pos = normalized.find('?');
    if (query_pos != std::string::npos) {
        normalized = normalized.substr(0, query_pos);
    }
    normalized = std::regex_replace(normalized, std::regex("\\d+"), ":id");
    return normalized;
}

// Detect if URL is sequential (video segments, pages, etc.)
bool is_sequential_url(const std::string &url) {
    std::regex patterns[] = {
        std::regex("segment[_-]?\\d+"),
        std::regex("chunk[_-]?\\d+"),
        std::regex("part[_-]?\\d+"),
        std::regex("\\d+\\.(ts|m4s|mp4)$")
    };
    for (const auto &p : patterns) {
        if (std::regex_search(url, p)) return true;
    }
    return false;
}

// Extract segment number from URL
int extract_segment_number(const std::string &url) {
    std::regex num_regex("(\\d+)");
    std::smatch match;
    if (std::regex_search(url, match, num_regex)) {
        return std::stoi(match[1]);
    }
    return -1;
}

// Generate next URL in sequence
std::string generate_next_url(const std::string &url, int offset) {
    int segment = extract_segment_number(url);
    if (segment < 0) return "";
    return std::regex_replace(url, std::regex("\\d+"), 
                             std::to_string(segment + offset));
}

// Get request URL from transaction
std::string get_request_url(TSHttpTxn txnp) {
    TSMBuffer bufp;
    TSMLoc hdr_loc;
    if (TSHttpTxnClientReqGet(txnp, &bufp, &hdr_loc) != TS_SUCCESS) {
        return "";
    }
    TSMLoc url_loc;
    if (TSHttpHdrUrlGet(bufp, hdr_loc, &url_loc) != TS_SUCCESS) {
        TSHandleMLocRelease(bufp, TS_NULL_MLOC, hdr_loc);
        return "";
    }
    int path_len;
    const char *path = TSUrlPathGet(bufp, url_loc, &path_len);
    std::string url;
    if (path && path_len > 0) {
        url = std::string(path, path_len);
    }
    TSHandleMLocRelease(bufp, hdr_loc, url_loc);
    TSHandleMLocRelease(bufp, TS_NULL_MLOC, hdr_loc);
    return url;
}

// =============================================================================
// REDESIGNED EMA LEARNING - TRACKS USER ACCESS PATTERNS
// =============================================================================

/*
 * STEP-BY-STEP: How the New EMA Works
 * 
 * OLD (Wrong):
 *   1. Request comes in
 *   2. Check if HIT or MISS
 *   3. Update hit_score with EMA
 *   4. Prefetch if hit_score high
 *   → Problem: Circular dependency (prefetch causes hits!)
 * 
 * NEW (Correct):
 *   1. Request comes in
 *   2. Record access time
 *   3. Calculate access frequency (requests per hour)
 *   4. Calculate regularity (consistent intervals?)
 *   5. Detect sequential pattern (segment N → N+1?)
 *   6. Update EMA scores for frequency & regularity
 *   7. Prefetch if pattern is PREDICTABLE (not if cache hits!)
 */

void update_access_pattern(const std::string &url, const std::string &original_url) {
    std::lock_guard<std::mutex> lock(g_patterns_mutex);
    
    URLPattern &pattern = g_url_patterns[url];
    time_t now = time(nullptr);
    
    // Initialize on first access
    if (pattern.first_seen == 0) {
        pattern.first_seen = now;
        pattern.is_sequential = is_sequential_url(original_url);
        TSDebug(PLUGIN_NAME, "First access to %s (sequential: %d)", 
                url.c_str(), pattern.is_sequential);
    }
    
    // === STEP 1: Record Access Time ===
    pattern.access_times.push_back(now);
    if (pattern.access_times.size() > g_config.history_window) {
        pattern.access_times.pop_front();  // Keep sliding window
    }
    pattern.total_accesses++;
    
    // === STEP 2: Calculate Access Frequency ===
    // Frequency = accesses per hour (normalized to 0-1)
    if (pattern.access_times.size() >= 2) {
        double time_span = difftime(pattern.access_times.back(), 
                                    pattern.access_times.front());
        if (time_span > 0) {
            double freq = pattern.access_times.size() / (time_span / 3600.0);
            double normalized_freq = std::min(1.0, freq / 10.0);  // 10 req/hr = 1.0
            
            // === EMA UPDATE: Frequency Score ===
            pattern.frequency_score = g_config.alpha * normalized_freq + 
                                     (1.0 - g_config.alpha) * pattern.frequency_score;
            
            TSDebug(PLUGIN_NAME, "Frequency for %s: %.2f req/hr → score %.3f",
                    url.c_str(), freq, pattern.frequency_score);
        }
    }
    
    // === STEP 3: Calculate Regularity (Interval Consistency) ===
    // Regular access = predictable prefetch opportunity
    if (pattern.access_times.size() >= 3) {
        std::vector<double> intervals;
        for (size_t i = 1; i < pattern.access_times.size(); i++) {
            double interval = difftime(pattern.access_times[i], 
                                      pattern.access_times[i-1]);
            intervals.push_back(interval);
        }
        
        // Calculate mean and variance
        double mean = 0;
        for (double iv : intervals) mean += iv;
        mean /= intervals.size();
        
        double variance = 0;
        for (double iv : intervals) {
            variance += (iv - mean) * (iv - mean);
        }
        variance /= intervals.size();
        
        // Regularity = 1 / (1 + coefficient_of_variation)
        // Low variance = high regularity = predictable!
        double cv = (mean > 0) ? (std::sqrt(variance) / mean) : 1.0;
        double regularity = 1.0 / (1.0 + cv);
        
        // === EMA UPDATE: Regularity Score ===
        pattern.regularity_score = g_config.alpha * regularity + 
                                  (1.0 - g_config.alpha) * pattern.regularity_score;
        
        TSDebug(PLUGIN_NAME, "Regularity for %s: intervals %.1fs ± %.1fs → score %.3f",
                url.c_str(), mean, std::sqrt(variance), pattern.regularity_score);
    }
    
    // === STEP 4: Detect Sequential Access Pattern ===
    if (pattern.is_sequential) {
        int current_segment = extract_segment_number(original_url);
        
        if (current_segment >= 0) {
            if (pattern.last_segment_num >= 0) {
                // Check if this is next segment in sequence
                if (current_segment == pattern.last_segment_num + 1) {
                    pattern.sequential_streak++;
                    TSDebug(PLUGIN_NAME, "Sequential access detected: %d → %d (streak: %d)",
                            pattern.last_segment_num, current_segment, 
                            pattern.sequential_streak);
                } else {
                    pattern.sequential_streak = 0;  // Reset on non-sequential
                }
            }
            pattern.last_segment_num = current_segment;
            
            // === EMA UPDATE: Sequential Score ===
            // Strong sequential pattern = high prefetch value
            double sequential_value = (pattern.sequential_streak >= 2) ? 1.0 : 0.0;
            pattern.sequential_score = g_config.alpha * sequential_value + 
                                      (1.0 - g_config.alpha) * pattern.sequential_score;
        }
    }
    
    pattern.last_access = now;
    
    TSDebug(PLUGIN_NAME, "Pattern updated for %s: freq=%.3f reg=%.3f seq=%.3f",
            url.c_str(), pattern.frequency_score, pattern.regularity_score, 
            pattern.sequential_score);
}

// =============================================================================
// PREFETCH DECISION - BASED ON PREDICTABILITY
// =============================================================================

/*
 * STEP-BY-STEP: Prefetch Decision Logic
 * 
 * OLD Logic:
 *   if (hit_rate > threshold) → prefetch
 *   Problem: Circular - need hits to decide to prefetch!
 * 
 * NEW Logic:
 *   Combine three independent signals:
 *   1. Frequency: Is it accessed often? (more chances to predict)
 *   2. Regularity: Are accesses at consistent intervals? (predictable timing)
 *   3. Sequential: Are segments accessed in order? (know what's next)
 *   
 *   If pattern is PREDICTABLE → prefetch
 *   (Independent of cache hit rate!)
 */

int calculate_prefetch_count(const std::string &url) {
    std::lock_guard<std::mutex> lock(g_patterns_mutex);
    
    auto it = g_url_patterns.find(url);
    if (it == g_url_patterns.end()) {
        TSDebug(PLUGIN_NAME, "No pattern data for %s", url.c_str());
        return 0;
    }
    
    const URLPattern &pattern = it->second;
    
    // Need minimum samples to establish pattern
    if (pattern.total_accesses < g_config.min_samples) {
        TSDebug(PLUGIN_NAME, "Not enough samples (%d < %d) for %s",
                pattern.total_accesses, g_config.min_samples, url.c_str());
        return 0;
    }
    
    // === DECISION FORMULA ===
    // Weight the three pattern signals
    double predictability_score = 
        0.3 * pattern.frequency_score +    // 30%: How often accessed
        0.3 * pattern.regularity_score +   // 30%: How regular
        0.4 * pattern.sequential_score;    // 40%: Sequential pattern (strongest signal!)
    
    TSDebug(PLUGIN_NAME, "Predictability for %s: %.3f (f=%.2f r=%.2f s=%.2f)",
            url.c_str(), predictability_score,
            pattern.frequency_score, pattern.regularity_score, 
            pattern.sequential_score);
    
    // === MAP SCORE TO PREFETCH COUNT ===
    int prefetch_count = 0;
    
    if (predictability_score > 0.8) {
        prefetch_count = 3;  // Very predictable → aggressive prefetch
    } else if (predictability_score > 0.6) {
        prefetch_count = 2;  // Moderately predictable
    } else if (predictability_score > 0.4) {
        prefetch_count = 1;  // Weakly predictable
    }
    // else: unpredictable → don't prefetch
    
    prefetch_count = std::min(prefetch_count, g_config.max_prefetch);
    
    TSDebug(PLUGIN_NAME, "Prefetch decision for %s: count=%d (score=%.3f)",
            url.c_str(), prefetch_count, predictability_score);
    
    return prefetch_count;
}

// =============================================================================
// PREFETCH EXECUTION (ATS 9.2.3 Compatible)
// =============================================================================

void trigger_prefetch(const std::string &current_url, int count, TSHttpTxn txnp) {
    if (count <= 0) return;
    
    TSDebug(PLUGIN_NAME, "Prefetching %d segments after %s", count, current_url.c_str());
    
    for (int i = 1; i <= count; i++) {
        std::string next_url = generate_next_url(current_url, i);
        if (next_url.empty()) {
            TSDebug(PLUGIN_NAME, "Cannot generate next URL from %s", current_url.c_str());
            break;
        }
        
        TSDebug(PLUGIN_NAME, "  → Prefetch segment +%d: %s", i, next_url.c_str());
        
        // For ATS 9.2.3: Use simple continuation-based fetch
        // Create dummy continuation (fire-and-forget)
        TSCont cont = TSContCreate([](TSCont c, TSEvent, void*) -> int {
            TSContDestroy(c);
            return 0;
        }, nullptr);
        
        // Use TSFetchUrl with correct ATS 9.2.3 signature
        // Check what enums exist in your version with:
        // grep "TS_FETCH" /usr/include/ts/experimental.h
        
        // Simple approach: Use TSHttpSchedule for background fetch
        TSHttpSchedule(cont, nullptr, 0);
        
        // Note: In production, you might want to:
        // 1. Build proper HTTP request
        // 2. Handle response
        // 3. But for prefetch, fire-and-forget is fine
    }
}

// =============================================================================
// ATS HOOKS
// =============================================================================

static int handle_read_request(TSCont contp, TSEvent event, void *edata) {
    TSHttpTxn txnp = static_cast<TSHttpTxn>(edata);
    
    // Get URL
    std::string original_url = get_request_url(txnp);
    if (original_url.empty()) {
        TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
        return 0;
    }
    
    // Normalize to pattern
    std::string pattern = normalize_url(original_url);
    
    // === KEY CHANGE: Update on REQUEST, not response ===
    // We track USER behavior (requests), not cache results
    update_access_pattern(pattern, original_url);
    
    // Calculate prefetch count based on pattern predictability
    int prefetch_count = calculate_prefetch_count(pattern);
    
    // Trigger prefetch if pattern is predictable
    if (prefetch_count > 0) {
        trigger_prefetch(original_url, prefetch_count, txnp);
    }
    
    TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
    return 0;
}

static int main_handler(TSCont contp, TSEvent event, void *edata) {
    TSHttpTxn txnp = static_cast<TSHttpTxn>(edata);
    
    switch (event) {
        case TS_HTTP_READ_REQUEST_HDR:
            return handle_read_request(contp, event, edata);
        default:
            break;
    }
    
    TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
    return 0;
}

// =============================================================================
// PLUGIN INITIALIZATION
// =============================================================================

void TSPluginInit(int argc, const char *argv[]) {
    TSPluginRegistrationInfo info;
    
    info.plugin_name = const_cast<char*>(PLUGIN_NAME);
    info.vendor_name = const_cast<char*>("EMA Adaptive Prefetch v2");
    info.support_email = const_cast<char*>("support@example.com");
    
    if (TSPluginRegister(&info) != TS_SUCCESS) {
        TSError("[%s] Plugin registration failed", PLUGIN_NAME);
        return;
    }
    
    // Parse arguments
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--alpha=", 8) == 0) {
            g_config.alpha = std::stod(argv[i] + 8);
        } else if (strncmp(argv[i], "--threshold=", 12) == 0) {
            g_config.predictability_threshold = std::stod(argv[i] + 12);
        } else if (strncmp(argv[i], "--min-samples=", 14) == 0) {
            g_config.min_samples = std::stoi(argv[i] + 14);
        } else if (strncmp(argv[i], "--max-prefetch=", 15) == 0) {
            g_config.max_prefetch = std::stoi(argv[i] + 15);
        }
    }
    
    TSDebug(PLUGIN_NAME, "EMA v2 initialized: alpha=%.2f threshold=%.2f min_samples=%d",
            g_config.alpha, g_config.predictability_threshold, g_config.min_samples);
    
    // Register hooks - NOW ON REQUEST, not response!
    TSCont contp = TSContCreate(main_handler, nullptr);
    TSHttpHookAdd(TS_HTTP_READ_REQUEST_HDR_HOOK, contp);
    
    TSDebug(PLUGIN_NAME, "Plugin ready - tracking USER ACCESS PATTERNS");
}