#include "llm_rate_limiter.h"
#include <algorithm>
#include <cmath>
#include <sstream>

namespace nexus {

LLMRateLimiter::LLMRateLimiter()
    : config_(),
      tokenBucket_(config_.initialTokens, config_.maxTokensPerMinute / 60.0),
      requestBucket_(config_.maxRequestsPerMinute, config_.maxRequestsPerMinute / 60.0) {
}

LLMRateLimiter::LLMRateLimiter(const Config& config)
    : config_(config), tokenBucket_(config.initialTokens, config.maxTokensPerMinute / 60.0),
      requestBucket_(config.maxRequestsPerMinute, config.maxRequestsPerMinute / 60.0) {
}

void LLMRateLimiter::refillTokenBucket(TokenBucket& bucket) const {
  auto now = std::chrono::steady_clock::now();
  auto elapsed = std::chrono::duration<double>(now - bucket.lastRefill).count();
  bucket.tokens = std::min(bucket.maxTokens, bucket.tokens + elapsed * bucket.refillRatePerSecond);
  bucket.lastRefill = now;
}

void LLMRateLimiter::refillRequestBucket(RequestBucket& bucket) const {
  auto now = std::chrono::steady_clock::now();
  auto elapsed = std::chrono::duration<double>(now - bucket.lastRefill).count();
  bucket.tokens = std::min(bucket.maxTokens, bucket.tokens + elapsed * bucket.refillRatePerSecond);
  bucket.lastRefill = now;
}

bool LLMRateLimiter::tryConsumeTokenBucket(TokenBucket& bucket, double tokens) const {
  if (bucket.tokens >= tokens) {
    bucket.tokens -= tokens;
    return true;
  }
  return false;
}

bool LLMRateLimiter::tryConsumeRequestBucket(RequestBucket& bucket) const {
  if (bucket.tokens >= 1.0) {
    bucket.tokens -= 1.0;
    return true;
  }
  return false;
}

LLMRateLimiter::RateLimitStatus LLMRateLimiter::makeStatus(bool allowed, bool warning, const std::string& limitType,
                                                           double tokensAvail, double tokensUsed,
                                                           std::chrono::seconds retryAfter,
                                                           const std::string& msg) const {

  RateLimitStatus status;
  status.allowed = allowed;
  status.warning = warning;
  status.tokensAvailable = tokensAvail;
  status.tokensUsed = tokensUsed;
  status.utilization = (config_.maxTokensPerMinute > 0) ? (tokensUsed / config_.maxTokensPerMinute) : 0.0;
  status.retryAfter = retryAfter;
  status.limitType = limitType;
  status.message = msg;
  return status;
}

LLMRateLimiter::RateLimitStatus LLMRateLimiter::checkRateLimit(int estimatedTokens) {
  std::lock_guard<std::mutex> lock(mutex_);

  refillTokenBucket(tokenBucket_);
  refillRequestBucket(requestBucket_);

  double tokensAvailable = tokenBucket_.tokens;
  double tokensUsed = config_.maxTokensPerMinute - tokensAvailable;
  double utilization = (config_.maxTokensPerMinute > 0) ? (tokensUsed / config_.maxTokensPerMinute) : 0.0;

  // Check token bucket
  if (!tryConsumeTokenBucket(tokenBucket_, estimatedTokens)) {
    totalRateLimited_++;

    // Calculate retry-after based on refill rate
    double tokensNeeded = estimatedTokens - tokenBucket_.tokens;
    double secondsToRefill = tokensNeeded / tokenBucket_.refillRatePerSecond;
    std::chrono::seconds retryAfter(static_cast<long>(std::ceil(secondsToRefill)));

    return makeStatus(false, true, "tokens", tokensAvailable, tokensUsed, retryAfter,
                      "Token rate limit exceeded. Estimated " + std::to_string(estimatedTokens) + " tokens needed, " +
                          std::to_string(static_cast<long>(tokensAvailable)) + " available.");
  }

  // Check request bucket
  if (!tryConsumeRequestBucket(requestBucket_)) {
    totalRateLimited_++;

    // Calculate retry-after based on request refill rate
    double secondsToRefill = (1.0 - requestBucket_.tokens) / requestBucket_.refillRatePerSecond;
    std::chrono::seconds retryAfter(static_cast<long>(std::ceil(secondsToRefill)));

    return makeStatus(false, true, "requests", tokensAvailable, tokensUsed, retryAfter, "Request rate limit exceeded.");
  }

  totalRequests_++;

  // Check warning threshold
  bool warning = utilization >= config_.warningThreshold;

  return makeStatus(true, warning, "none", tokensAvailable - estimatedTokens, tokensUsed + estimatedTokens,
                    std::chrono::seconds(0), "");
}

void LLMRateLimiter::recordUsage(const TokenUsage& usage) {
  std::lock_guard<std::mutex> lock(mutex_);

  // Add tokens back to bucket (refund unused estimated tokens)
  // This is a simplification - ideally we'd track estimated vs actual
  // For now, we just ensure the bucket reflects actual usage
  refillTokenBucket(tokenBucket_);

  // If we consumed more than estimated, we need to account for it
  // If we consumed less, the bucket already has the extra tokens
  // The checkRateLimit consumed estimatedTokens, so we adjust:
  // We don't know the exact estimate here, so we just track cumulative usage

  totalInputTokens_ += usage.inputTokens;
  totalOutputTokens_ += usage.outputTokens;
  totalCacheReadTokens_ += usage.cacheReadTokens;
  totalCacheWriteTokens_ += usage.cacheWriteTokens;
}

void LLMRateLimiter::recordUsageFromHeaders(const std::string& remainingTokensHeader,
                                            const std::string& resetTokensHeader,
                                            const std::string& limitTokensHeader) {

  std::lock_guard<std::mutex> lock(mutex_);

  if (!remainingTokensHeader.empty()) {
    try {
      long remaining = std::stol(remainingTokensHeader);
      tokenBucket_.tokens = static_cast<double>(remaining);
    } catch (...) {
      // Ignore parse errors
    }
  }

  if (!limitTokensHeader.empty()) {
    try {
      long limit = std::stol(limitTokensHeader);
      tokenBucket_.maxTokens = static_cast<double>(limit);
      config_.maxTokensPerMinute = static_cast<double>(limit);
      tokenBucket_.refillRatePerSecond = config_.maxTokensPerMinute / 60.0;
    } catch (...) {
      // Ignore parse errors
    }
  }

  if (!resetTokensHeader.empty()) {
    try {
      long resetUnixSec = std::stol(resetTokensHeader);
      auto resetTime = std::chrono::system_clock::from_time_t(resetUnixSec);
      auto now = std::chrono::system_clock::now();
      auto delay = std::chrono::duration_cast<std::chrono::seconds>(resetTime - now);
      if (delay.count() > 0) {
        // The bucket will refill naturally, but we can note the reset time
        // For now, we just ensure tokens don't exceed max
        tokenBucket_.tokens = std::min(tokenBucket_.tokens, tokenBucket_.maxTokens);
      }
    } catch (...) {
      // Ignore parse errors
    }
  }
}

std::chrono::milliseconds LLMRateLimiter::handleRateLimitResponse(long httpCode, const std::string& retryAfterHeader,
                                                                  const std::string& resetTokensHeader,
                                                                  const std::string& limitTokensHeader) {

  std::lock_guard<std::mutex> lock(mutex_);

  totalRateLimited_++;

  // Update from headers if available
  if (!limitTokensHeader.empty()) {
    try {
      long limit = std::stol(limitTokensHeader);
      tokenBucket_.maxTokens = static_cast<double>(limit);
      config_.maxTokensPerMinute = static_cast<double>(limit);
      tokenBucket_.refillRatePerSecond = config_.maxTokensPerMinute / 60.0;
    } catch (...) {
    }
  }

  // Parse retry-after header (seconds or HTTP date)
  std::chrono::milliseconds retryDelay(0);

  if (!retryAfterHeader.empty()) {
    try {
      // Try parsing as seconds
      long seconds = std::stol(retryAfterHeader);
      retryDelay = std::chrono::milliseconds(seconds * 1000);
    } catch (...) {
      // Could parse as HTTP date, but for simplicity just use default
      retryDelay = std::chrono::milliseconds(60000); // 1 minute default
    }
  } else if (!resetTokensHeader.empty()) {
    try {
      long resetUnixSec = std::stol(resetTokensHeader);
      auto resetTime = std::chrono::system_clock::from_time_t(resetUnixSec);
      auto now = std::chrono::system_clock::now();
      auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(resetTime - now);
      if (delay.count() > 0) {
        retryDelay = delay;
      } else {
        retryDelay = std::chrono::milliseconds(60000);
      }
    } catch (...) {
      retryDelay = std::chrono::milliseconds(60000);
    }
  } else {
    // Exponential backoff default: 1 min, 2 min, 4 min, etc.
    retryDelay = std::chrono::milliseconds(60000);
  }

  // Cap at reasonable maximum (e.g., 1 hour)
  auto maxDelay = std::chrono::milliseconds(3600000);
  if (retryDelay > maxDelay) {
    retryDelay = maxDelay;
  }

  // Drain the token bucket to reflect rate limit hit
  tokenBucket_.tokens = std::max(0.0, tokenBucket_.tokens - config_.reserveTokens);

  return retryDelay;
}

LLMRateLimiter::RateLimitStatus LLMRateLimiter::getStatus() const {
  std::lock_guard<std::mutex> lock(mutex_);

  refillTokenBucket(tokenBucket_);
  refillRequestBucket(requestBucket_);

  double tokensAvailable = tokenBucket_.tokens;
  double tokensUsed = config_.maxTokensPerMinute - tokensAvailable;
  double utilization = (config_.maxTokensPerMinute > 0) ? (tokensUsed / config_.maxTokensPerMinute) : 0.0;

  bool warning = utilization >= config_.warningThreshold;

  return makeStatus(true, warning, "none", tokensAvailable, tokensUsed, std::chrono::seconds(0), "");
}

void LLMRateLimiter::reset() {
  std::lock_guard<std::mutex> lock(mutex_);

  tokenBucket_ = TokenBucket(config_.initialTokens, config_.maxTokensPerMinute / 60.0);
  requestBucket_ = RequestBucket(config_.maxRequestsPerMinute, config_.maxRequestsPerMinute / 60.0);

  totalInputTokens_ = 0;
  totalOutputTokens_ = 0;
  totalCacheReadTokens_ = 0;
  totalCacheWriteTokens_ = 0;
  totalRequests_ = 0;
  totalRateLimited_ = 0;
}

void LLMRateLimiter::updateConfig(const Config& config) {
  std::lock_guard<std::mutex> lock(mutex_);

  config_ = config;
  tokenBucket_.maxTokens = config.initialTokens;
  tokenBucket_.refillRatePerSecond = config.maxTokensPerMinute / 60.0;
  tokenBucket_.tokens = std::min(tokenBucket_.tokens, tokenBucket_.maxTokens);

  requestBucket_.maxTokens = config.maxRequestsPerMinute;
  requestBucket_.refillRatePerSecond = config.maxRequestsPerMinute / 60.0;
  requestBucket_.tokens = std::min(requestBucket_.tokens, requestBucket_.maxTokens);
}

} // namespace nexus