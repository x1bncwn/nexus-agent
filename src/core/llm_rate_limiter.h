#ifndef NEXUS_LLM_RATE_LIMITER_H
#define NEXUS_LLM_RATE_LIMITER_H

#include <string>
#include <mutex>
#include <chrono>
#include <optional>
#include <atomic>
#include <sstream>

namespace nexus {

/// THE OUTPUT ALLOWANCE THE PRE-CHECK CHARGES ✓ (2026-11-19 ✓ — the live
/// defect ✓): a `max_tokens` CAP is a CEILING ✓, not a reservation ✓ (the
/// same rule the operator applied to the distiller's cap ✓). The old
/// estimate charged the WHOLE cap ✓ as if it were always spent ✓ — with the
/// operator's config (max_tokens = 262144 ✓) that was 262766 tokens against
/// a 200000-token-per-minute budget ✓ → EVERY sync call was refused ✓ (the
/// live NIM run: the subagent's child engine was dead ✓ — "Rate limit
/// exceeded" ✓ ×3 ✓). The ACTUAL usage is recorded separately ✓
/// (recordUsage ✓) — the bucket still guards the quota ✓ — so the pre-check
/// charges the input ✓ plus this bounded allowance ✓.
inline constexpr int kRateLimitOutputAllowance = 8192;

/// THE REQUEST'S COST ESTIMATE ✓ (2026-11-19 ✓): the input tokens ✓ (chars/4
/// ✓ — the house estimator ✓) + a fixed margin ✓ + the output allowance ✓
/// (capped by the request's own max_tokens ✓ — a smaller cap costs less ✓).
inline int estimateRequestTokens(const std::string& prompt, int maxTokens) {
  const int input = static_cast<int>(prompt.size() / 4) + 500;
  const int allowance =
      maxTokens > 0 ? (maxTokens < kRateLimitOutputAllowance
                           ? maxTokens
                           : kRateLimitOutputAllowance)
                    : kRateLimitOutputAllowance;
  return input + allowance;
}

/**
 * Token bucket rate limiter for LLM API calls.
 * Tracks token usage from API responses and enforces rate limits
 * based on token consumption rather than just request count.
 */
class LLMRateLimiter {
public:
    struct Config {
        // Maximum tokens per minute (TPM) - standard rate limit dimension
        double maxTokensPerMinute = 200000.0;

        // Maximum requests per minute (RPM) - secondary limit
        double maxRequestsPerMinute = 50.0;

        // Initial tokens available (allows burst)
        double initialTokens = 200000.0;

        // Warning threshold (0.0-1.0) - when to start warning
        double warningThreshold = 0.8;

        // Minimum tokens to keep in reserve
        double reserveTokens = 1000.0;

        Config() = default;
        Config(double maxTPM, double maxRPM, double initTokens, double warnThreshold, double reserve)
            : maxTokensPerMinute(maxTPM), maxRequestsPerMinute(maxRPM), initialTokens(initTokens),
              warningThreshold(warnThreshold), reserveTokens(reserve) {}
    };

    struct TokenUsage {
        int inputTokens = 0;
        int outputTokens = 0;
        int cacheReadTokens = 0;
        int cacheWriteTokens = 0;

        int totalTokens() const {
            return inputTokens + outputTokens + cacheReadTokens + cacheWriteTokens;
        }
    };

    struct RateLimitStatus {
        bool allowed = true;
        bool warning = false;
        double tokensAvailable = 0.0;
        double tokensUsed = 0.0;
        double utilization = 0.0;  // 0.0 to 1.0
        std::chrono::seconds retryAfter{0};
        std::string limitType;  // "tokens" or "requests"
        std::string message;
    };

    LLMRateLimiter();
    explicit LLMRateLimiter(const Config& config);
    ~LLMRateLimiter() = default;

    // Non-copyable, non-movable (due to mutex)
    LLMRateLimiter(const LLMRateLimiter&) = delete;
    LLMRateLimiter& operator=(const LLMRateLimiter&) = delete;
    LLMRateLimiter(LLMRateLimiter&&) = delete;
    LLMRateLimiter& operator=(LLMRateLimiter&&) = delete;

    /**
     * Check if a request with estimated tokens can proceed.
     * Returns status with retry-after if rate limited.
     */
    RateLimitStatus checkRateLimit(int estimatedTokens = 1000);

    /**
     * Record actual token usage from API response.
     * Updates internal token counters and refills bucket.
     */
    void recordUsage(const TokenUsage& usage);

    /**
     * Record token usage from response headers (if API provides them).
     * Expected headers: x-ratelimit-remaining-tokens, x-ratelimit-reset-tokens, etc.
     */
    void recordUsageFromHeaders(const std::string& remainingTokensHeader,
                                 const std::string& resetTokensHeader,
                                 const std::string& limitTokensHeader);

    /**
     * Handle 429 rate limit response.
     * Updates internal state and returns retry delay.
     */
    std::chrono::milliseconds handleRateLimitResponse(
        long httpCode,
        const std::string& retryAfterHeader,
        const std::string& resetTokensHeader,
        const std::string& limitTokensHeader);

    /**
     * Get current status without consuming tokens.
     */
    RateLimitStatus getStatus() const;

    /**
     * Reset the rate limiter (e.g., on config change).
     */
    void reset();

    /**
     * Update configuration at runtime.
     */
    void updateConfig(const Config& config);

    const Config& getConfig() const { return config_; }

private:
    struct TokenBucket {
        double tokens;
        double maxTokens;
        double refillRatePerSecond;  // tokens per second
        std::chrono::steady_clock::time_point lastRefill;

        TokenBucket() = default;
        TokenBucket(double maxT, double rate)
            : tokens(maxT), maxTokens(maxT), refillRatePerSecond(rate),
              lastRefill(std::chrono::steady_clock::now()) {}
    };

    struct RequestBucket {
        double tokens;
        double maxTokens;
        double refillRatePerSecond;
        std::chrono::steady_clock::time_point lastRefill;

        RequestBucket() = default;
        RequestBucket(double maxR, double rate)
            : tokens(maxR), maxTokens(maxR), refillRatePerSecond(rate),
              lastRefill(std::chrono::steady_clock::now()) {}
    };

    Config config_;
    mutable std::mutex mutex_;

    mutable TokenBucket tokenBucket_;
    mutable RequestBucket requestBucket_;

    // Track cumulative usage for statistics
    std::atomic<long long> totalInputTokens_{0};
    std::atomic<long long> totalOutputTokens_{0};
    std::atomic<long long> totalCacheReadTokens_{0};
    std::atomic<long long> totalCacheWriteTokens_{0};
    std::atomic<long long> totalRequests_{0};
    std::atomic<long long> totalRateLimited_{0};

    void refillTokenBucket(TokenBucket& bucket) const;
    void refillRequestBucket(RequestBucket& bucket) const;
    bool tryConsumeTokenBucket(TokenBucket& bucket, double tokens) const;
    bool tryConsumeRequestBucket(RequestBucket& bucket) const;

    RateLimitStatus makeStatus(bool allowed, bool warning, const std::string& limitType,
                               double tokensAvail, double tokensUsed,
                               std::chrono::seconds retryAfter, const std::string& msg) const;
};

} // namespace nexus

#endif // NEXUS_LLM_RATE_LIMITER_H