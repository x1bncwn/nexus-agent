#include "api_key_rotator.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>

namespace nexus {

namespace {

// Trims ASCII whitespace from both ends.
std::string trim(std::string s) {
  auto isSp = [](unsigned char c) { return std::isspace(c) != 0; };
  auto b = std::find_if_not(s.begin(), s.end(), isSp);
  auto e = std::find_if_not(s.rbegin(), s.rend(), isSp).base();
  if (b >= e) return {};
  return std::string(b, e);
}

// Parses a non-negative base-10 integer for the delta-seconds form of
// Retry-After. Returns nullopt on any malformed/negative value.
std::optional<long long> parseDeltaSeconds(const std::string& v) {
  std::string t = trim(v);
  if (t.empty()) return std::nullopt;
  long long n = 0;
  std::from_chars_result res = std::from_chars(t.data(), t.data() + t.size(), n);
  if (res.ec != std::errc() || res.ptr != t.data() + t.size()) {
    return std::nullopt;
  }
  if (n < 0) return std::nullopt;
  return n;
}

} // namespace

std::optional<std::chrono::seconds> ApiKeyRotator::parseRetryAfter(const std::string& headerValue,
                                                                   std::chrono::seconds maxSeconds) {
  if (headerValue.empty()) return std::nullopt;

  // Try delta-seconds first (common case).
  if (auto n = parseDeltaSeconds(headerValue)) {
    auto capped = std::min<std::chrono::seconds::rep>(*n, maxSeconds.count());
    return std::chrono::seconds(capped);
  }

  // Fall back to HTTP-date (IMF-fixdate) per RFC 7231. Use timegm to interpret
  // the broken-down UTC time without timezone shenanigans.
  std::tm tm{};
  std::string t = trim(headerValue);
  // strptime may be unavailable on some platforms; tm_year is years since 1900.
  // We hand-parse the canonical IMF-fixdate: "Wkd, DD Mon YYYY HH:MM:SS GMT".
  static const char* months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  int day, year, hh, mm, ss;
  char wkd[16] = {0}, mon[4] = {0}, tz[8] = {0};
  // We deliberately keep parsing lax about weekday text and weekday punctuation.
  if (std::sscanf(t.c_str(), "%15[^,], %d %3s %d %d:%d:%d %7s",
                  wkd, &day, mon, &year, &hh, &mm, &ss, tz) != 8) {
    return std::nullopt;
  }
  if (std::strcmp(tz, "GMT") != 0) return std::nullopt;
  int monIdx = -1;
  for (int i = 0; i < 12; ++i) {
    if (std::strcmp(mon, months[i]) == 0) { monIdx = i; break; }
  }
  if (monIdx < 0) return std::nullopt;
  if (day < 1 || day > 31 || year < 1970 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) {
    return std::nullopt;
  }
  tm.tm_year = year - 1900;
  tm.tm_mon = monIdx;
  tm.tm_mday = day;
  tm.tm_hour = hh;
  tm.tm_min = mm;
  tm.tm_sec = ss;
  tm.tm_isdst = 0;
  std::time_t target = ::timegm(&tm);
  if (target == static_cast<std::time_t>(-1)) return std::nullopt;
  std::time_t now = std::time(nullptr);
  long long diff = static_cast<long long>(target) - static_cast<long long>(now);
  if (diff < 0) diff = 0;
  auto capped = std::min<long long>(diff, maxSeconds.count());
  return std::chrono::seconds(capped);
}

std::size_t ApiKeyRotator::currentIndex() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return currentIndex_;
}

ApiKeyRotator::ApiKeyRotator(std::vector<Provider> providers,
                             std::size_t startIndex) {
  setKeys(std::move(providers));
  std::lock_guard<std::mutex> lock(mutex_);
  if (!keys_.empty()) currentIndex_ = startIndex % keys_.size();
}

ApiKeyRotator::ApiKeyRotator(std::vector<Provider> providers) {
  setKeys(std::move(providers));
}

void ApiKeyRotator::setKeys(std::vector<Provider> providers) {
  std::lock_guard<std::mutex> lock(mutex_);
  keys_.clear();
  keys_.reserve(providers.size());
  // Drop providers with no URL — a provider without an endpoint is unusable.
  // Empty keys are kept: some local endpoints genuinely need no auth.
  for (auto& p : providers) {
    if (!p.apiUrl.empty()) keys_.push_back(std::move(p));
  }
  currentIndex_ = 0;
  triedSinceReset_ = 0;
  lastRetryAfter_.reset();
}

std::vector<Provider> ApiKeyRotator::keys() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return keys_;
}

std::size_t ApiKeyRotator::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return keys_.size();
}

bool ApiKeyRotator::empty() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return keys_.empty();
}

std::size_t ApiKeyRotator::currentKeyIndex() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return keys_.empty() ? 0 : currentIndex_;
}

Provider ApiKeyRotator::currentProvider() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (keys_.empty()) return {};
  return keys_[currentIndex_];
}

bool ApiKeyRotator::onRateLimited(std::optional<std::chrono::seconds> retryAfterHint) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (retryAfterHint) lastRetryAfter_ = retryAfterHint;

  // With zero or one keys there is nothing to rotate to: declare exhaustion.
  if (keys_.size() <= 1) {
    triedSinceReset_ = keys_.size(); // mark exhausted
    return false;
  }

  ++triedSinceReset_;
  if (triedSinceReset_ >= keys_.size()) {
    // Every key has now been tried since the last reset: signal "sleep,
    // then resume" rather than immediate retry.
    rotateLocked(); // wrap so the next logical request starts fresh-ish
    return false;
  }
  rotateLocked();
  return true;
}

std::chrono::seconds ApiKeyRotator::currentRetryAfter(std::chrono::seconds fallback) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return lastRetryAfter_.value_or(fallback);
}

void ApiKeyRotator::reset() {
  std::lock_guard<std::mutex> lock(mutex_);
  triedSinceReset_ = 0;
  lastRetryAfter_.reset();
}

void ApiKeyRotator::advanceForNextRequest() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (keys_.size() < 2) return;
  currentIndex_ = (currentIndex_ + 1) % keys_.size();
}

void ApiKeyRotator::rotateLocked() {
  if (keys_.empty()) return;
  currentIndex_ = (currentIndex_ + 1) % keys_.size();
}

} // namespace nexus
