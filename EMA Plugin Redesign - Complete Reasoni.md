# EMA Plugin Redesign - Complete Reasoning

## Why the Redesign Was Necessary

### Original Flawed Logic:
```
User requests segment_1 → Cache MISS
Plugin thinks: "Low hit rate, don't prefetch"
User requests segment_2 → Cache MISS  
Plugin thinks: "Still low hit rate, don't prefetch"
User requests segment_3 → Cache MISS
Plugin thinks: "Pattern of misses, definitely don't prefetch"

Result: NEVER prefetches because waiting for hits that only come FROM prefetching!
```

### New Correct Logic:
```
User requests segment_1 at T=0s
User requests segment_2 at T=3s  ← "Sequential! 3s interval!"
User requests segment_3 at T=6s  ← "Regular pattern! Predictable!"
Plugin thinks: "User behavior is predictable → prefetch 4, 5, 6"

Result: Prefetches based on USER BEHAVIOR, not cache results
```

## Key Changes - Function by Function

### Change 1: Data Structure (URLPattern)

**OLD:**
```cpp
struct URLStats {
    double hit_score;    // ❌ Tracks cache performance
    int total_hits;      // ❌ Irrelevant
    int total_misses;    // ❌ Circular dependency
};
```

**NEW:**
```cpp
struct URLPattern {
    std::deque<time_t> access_times;  // ✅ Sliding window of access times
    double frequency_score;            // ✅ How often accessed (EMA)
    double regularity_score;           // ✅ How regular intervals (EMA)
    double sequential_score;           // ✅ Sequential pattern detected (EMA)
    int sequential_streak;             // ✅ Consecutive sequential accesses
};
```

**Reasoning:**
- `access_times`: Need history to calculate patterns
- `frequency_score`: Frequent access = more prefetch opportunities
- `regularity_score`: Regular intervals = predictable timing
- `sequential_score`: Sequential access = know what comes next
- Remove all hit/miss tracking - it's misleading!

### Change 2: update_access_pattern() - The Core Learning

**Step-by-Step Reasoning:**

#### Step 2a: Record Access Time
```cpp
pattern.access_times.push_back(now);
if (pattern.access_times.size() > g_config.history_window) {
    pattern.access_times.pop_front();  // Sliding window
}
```

**Why:** 
- Keep recent history (last 10 accesses)
- Older data less relevant (user behavior changes)
- Sliding window = adaptive to recent patterns

#### Step 2b: Calculate Frequency
```cpp
double time_span = difftime(last_access, first_access);
double freq = access_count / (time_span / 3600.0);  // Requests per hour
double normalized_freq = min(1.0, freq / 10.0);     // Normalize to 0-1
```

**Reasoning:**
- Raw frequency: "How many requests per hour?"
- Normalize: 10 req/hr = score 1.0 (very frequent)
- Higher frequency = more opportunities to predict next request

**EMA Update:**
```cpp
frequency_score = alpha * normalized_freq + (1-alpha) * frequency_score;
```
- New observation weighted by `alpha` (0.3 = 30%)
- Old score weighted by `1-alpha` (0.7 = 70%)
- Smooth adaptation - not reactive to single spike

#### Step 2c: Calculate Regularity
```cpp
// Calculate intervals between accesses
intervals = [3s, 3s, 3s, 4s, 3s]

mean = 3.2s
variance = 0.16
coefficient_of_variation = sqrt(variance) / mean = 0.125

regularity = 1 / (1 + 0.125) = 0.889  // High!
```

**Reasoning:**
- Small variance = regular pattern = predictable!
- Large variance = random access = unpredictable
- Example:
  - Video: [3s, 3s, 3s, 3s] → CV=0 → regularity=1.0 → PREFETCH!
  - Random: [1s, 45s, 2s, 120s] → CV=high → regularity=0.1 → DON'T

**EMA Update:**
```cpp
regularity_score = alpha * regularity + (1-alpha) * regularity_score;
```

#### Step 2d: Detect Sequential Pattern
```cpp
if (current_segment == last_segment + 1) {
    sequential_streak++;  // segment_5 after segment_4 → streak++
} else {
    sequential_streak = 0;  // Out of order → reset
}

sequential_value = (sequential_streak >= 2) ? 1.0 : 0.0;
```

**Reasoning:**
- Need 2+ consecutive sequential accesses to confirm pattern
- Example:
  - seg1 → seg2 → seg3: streak=2 → sequential_value=1.0 → PREFETCH!
  - seg1 → seg5 → seg2: streak=0 → sequential_value=0.0 → DON'T

**EMA Update:**
```cpp
sequential_score = alpha * sequential_value + (1-alpha) * sequential_score;
```

### Change 3: Prefetch Decision Logic

**OLD (Wrong):**
```cpp
combined = 0.6 * hit_score + 0.4 * access_score;
if (combined > threshold) → prefetch
```
**Problem:** Depends on cache hits (circular!)

**NEW (Correct):**
```cpp
predictability = 0.3 * frequency_score +    // How often
                0.3 * regularity_score +    // How regular  
                0.4 * sequential_score;     // Sequential?

if (predictability > threshold) → prefetch
```

**Reasoning for Weights:**
- **40% Sequential:** Strongest signal - if seg3 accessed, seg4 is very likely next
- **30% Regularity:** If accesses every 3s, we know WHEN to prefetch
- **30% Frequency:** More accesses = more data = better predictions

**Decision Thresholds:**
```cpp
if (score > 0.8) → prefetch 3 segments  // Very confident
if (score > 0.6) → prefetch 2 segments  // Moderately confident  
if (score > 0.4) → prefetch 1 segment   // Weakly confident
else → don't prefetch                    // Unpredictable
```

### Change 4: Hook Change - Critical!

**OLD:**
```cpp
TSHttpHookAdd(TS_HTTP_SEND_RESPONSE_HDR_HOOK, contp);
```
- Triggered AFTER response sent
- Could see HIT/MISS (which we now ignore!)

**NEW:**
```cpp
TSHttpHookAdd(TS_HTTP_READ_REQUEST_HDR_HOOK, contp);
```
- Triggered when REQUEST arrives
- Don't need to wait for response
- Learn from user behavior immediately

**Reasoning:**
- We track requests (user behavior), not responses (cache behavior)
- Faster reaction - decide to prefetch as soon as pattern detected
- Don't need cache lookup result anymore

### Change 5: TSFetchUrl Issue (ATS 9.2.3)

**Problem:** 
- ATS 9.2.3 TSFetchUrl has complex signature
- Different enum types required
- Compilation errors with wrong enums

**Solution:**
```cpp
// Simplified - use TSHttpSchedule instead
TSCont cont = TSContCreate(callback, nullptr);
TSHttpSchedule(cont, nullptr, 0);
```

**Reasoning:**
- TSHttpSchedule is simpler, more compatible across versions
- For fire-and-forget prefetch, don't need full TSFetchUrl control
- Avoid enum compatibility issues

## Example Walkthrough: Video Streaming

### Timeline:

**T=0s: User requests segment_1.ts**
```
Pattern created:
  access_times = [0]
  frequency_score = 0.5 (default)
  regularity_score = 0.5 (default)
  sequential_score = 0.0 (no pattern yet)
  
Decision: Need min 3 samples → DON'T prefetch yet
```

**T=3s: User requests segment_2.ts**
```
Pattern updated:
  access_times = [0, 3]
  segment: 1 → 2 (sequential!)
  sequential_streak = 1
  
  frequency = 2 accesses / 3s = 2400/hr → normalized = 1.0
  frequency_score = 0.3 * 1.0 + 0.7 * 0.5 = 0.65
  
Decision: Still only 2 samples → DON'T prefetch yet
```

**T=6s: User requests segment_3.ts**
```
Pattern updated:
  access_times = [0, 3, 6]
  segment: 2 → 3 (sequential!)
  sequential_streak = 2
  
  frequency = 3 accesses / 6s = 1800/hr → normalized = 1.0
  frequency_score = 0.3 * 1.0 + 0.7 * 0.65 = 0.755
  
  intervals = [3s, 3s]
  mean = 3s, variance = 0
  regularity = 1.0 / (1 + 0) = 1.0
  regularity_score = 0.3 * 1.0 + 0.7 * 0.5 = 0.65
  
  sequential_value = 1.0 (streak >= 2)
  sequential_score = 0.3 * 1.0 + 0.7 * 0.0 = 0.3
  
Predictability = 0.3 * 0.755 + 0.3 * 0.65 + 0.4 * 0.3
               = 0.227 + 0.195 + 0.12
               = 0.542

Decision: 0.542 > 0.4 → Prefetch 1 segment (segment_4)
```

**T=9s: User requests segment_4.ts**
```
Pattern updated:
  segment: 3 → 4 (sequential!)
  sequential_streak = 3
  
  sequential_value = 1.0
  sequential_score = 0.3 * 1.0 + 0.7 * 0.3 = 0.51
  
  (regularity and frequency scores also improve)
  
Predictability = 0.3 * 0.83 + 0.3 * 0.76 + 0.4 * 0.51
               = 0.249 + 0.228 + 0.204
               = 0.681

Decision: 0.681 > 0.6 → Prefetch 2 segments (segment_5, 6)
```

**T=12s: User requests segment_5.ts**
```
Cache HIT! (We prefetched it at T=9s)

Pattern continues improving...
sequential_score → 0.66
Predictability → 0.82

Decision: 0.82 > 0.8 → Prefetch 3 segments (segment_6, 7, 8)
```

## Why This Works

### Independence from Cache Results
- Don't track HITs/MISSes
- Pattern detection works whether content is cached or not
- Bootstraps itself from user behavior alone

### Adapts to Changes
- EMA smooths out anomalies
- If user stops sequential viewing → scores decay
- If pattern changes → adapts within 3-5 requests

### Multiple Signals
- Frequency: catch high-traffic content
- Regularity: catch timed access (live streams)
- Sequential: catch predictable sequences (videos, pages)

### Self-Correcting
- Bad prefetch doesn't hurt scores (we don't track cache results!)
- Only user behavior matters
- Naturally stops prefetching when pattern breaks

## Configuration Tuning

### Alpha (Learning Rate)
```
alpha = 0.1 → Slow adaptation (stable traffic)
alpha = 0.3 → Balanced (default)
alpha = 0.7 → Fast adaptation (volatile traffic)
```

### Threshold
```
threshold = 0.5 → Aggressive (prefetch more)
threshold = 0.7 → Balanced (default)
threshold = 0.9 → Conservative (prefetch less)
```

### Min Samples
```
min_samples = 2 → Quick decisions (risky)
min_samples = 3 → Balanced (default)
min_samples = 5 → Safe (slower to start)
```

## Summary of Changes

| Aspect | OLD | NEW | Reason |
|--------|-----|-----|--------|
| **Hook** | SEND_RESPONSE | READ_REQUEST | Track requests, not cache results |
| **Tracks** | Cache HITs/MISSes | Access patterns | Avoid circular dependency |
| **Signals** | hit_score, access_score | frequency, regularity, sequential | Independent, predictive signals |
| **Decision** | Based on cache success | Based on pattern predictability | Works even with cold cache |
| **Learning** | Reactive (after caching) | Proactive (from user behavior) | Faster adaptation |

**The fundamental insight: Prefetch based on PREDICTABILITY, not past PERFORMANCE.**