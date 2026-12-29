// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_TESTING_METRICS_TEST_UTILS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_TESTING_METRICS_TEST_UTILS_H

#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <opentelemetry/common/attribute_value.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/string_view.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/nostd/variant.h>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
namespace testing {

struct CapturedMetricAttrs {
  std::map<std::string, std::string> strings;
  std::map<std::string, std::int64_t> ints;
};

/// Extracts string and `int64_t` attributes from a `KeyValueIterable`, failing
/// the test on any unexpected attribute type or duplicate key (including
/// across string and integer attributes).
inline CapturedMetricAttrs ExtractMetricAttrs(
    opentelemetry::common::KeyValueIterable const& iterable) {
  CapturedMetricAttrs result;
  std::set<std::string> seen;
  iterable.ForEachKeyValue(
      [&](opentelemetry::nostd::string_view key,
          opentelemetry::common::AttributeValue value) noexcept {
        std::string const k(key.data(), key.size());
        if (!seen.insert(k).second) {
          ADD_FAILURE() << "Duplicate attribute key: " << k;
        }
        if (auto const* sv =
                opentelemetry::nostd::get_if<opentelemetry::nostd::string_view>(
                    &value)) {
          result.strings.emplace(k, std::string(sv->data(), sv->size()));
        } else if (auto const* i =
                       opentelemetry::nostd::get_if<std::int64_t>(&value)) {
          result.ints.emplace(k, *i);
        } else {
          ADD_FAILURE() << "Unexpected attribute type for key: " << k;
        }
        return true;
      });
  return result;
}

/// Extracts string-only attributes from a `KeyValueIterable`, failing the test
/// on any non-string attribute or duplicate key.
inline std::map<std::string, std::string> ExtractStringMetricAttrs(
    opentelemetry::common::KeyValueIterable const& iterable) {
  std::map<std::string, std::string> result;
  iterable.ForEachKeyValue(
      [&](opentelemetry::nostd::string_view key,
          opentelemetry::common::AttributeValue value) noexcept {
        std::string const k(key.data(), key.size());
        if (auto const* sv =
                opentelemetry::nostd::get_if<opentelemetry::nostd::string_view>(
                    &value)) {
          if (!result.emplace(k, std::string(sv->data(), sv->size())).second) {
            ADD_FAILURE() << "Duplicate attribute key: " << k;
          }
        } else {
          ADD_FAILURE() << "Unexpected non-string attribute for key: " << k;
        }
        return true;
      });
  return result;
}

/// Extracts an `int64_t` test marker stored under `"trace_marker"` in @p ctx.
inline std::int64_t ExtractContextMarker(
    opentelemetry::context::Context const& ctx) {
  opentelemetry::context::ContextValue const val = ctx.GetValue("trace_marker");
  auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
  return marker ? *marker : std::int64_t{0};
}

/// Builds a `DebugRequestMetrics` wired to @p stall_hist for
/// `gcp.storage.client.stall.duration` and null instruments for the other debug
/// metrics.
inline std::shared_ptr<storage_internal::DebugRequestMetrics>
MakeStallDebugRequestMetrics(
    std::unique_ptr<::testing::StrictMock<testing_util::MockHistogram<double>>>
        stall_hist,
    std::string server_address) {
  using DoubleHistPtr = opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::Histogram<double>>;
  using UpDownCounterPtr = opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::UpDownCounter<std::int64_t>>;

  auto meter = std::make_shared<testing_util::MockMeter>();
  EXPECT_CALL(*meter, CreateInt64UpDownCounter(::testing::_, ::testing::_,
                                               ::testing::_))
      .WillOnce(::testing::Return(::testing::ByMove(UpDownCounterPtr{})));
  EXPECT_CALL(*meter,
              CreateDoubleHistogram(opentelemetry::nostd::string_view(
                                        "gcp.storage.client.stall.duration"),
                                    ::testing::_, ::testing::_))
      .WillOnce(::testing::Return(
          ::testing::ByMove(DoubleHistPtr(stall_hist.release()))));
  EXPECT_CALL(*meter,
              CreateDoubleHistogram(
                  opentelemetry::nostd::string_view(
                      "gcp.storage.client.auth.credential_refresh.duration"),
                  ::testing::_, ::testing::_))
      .WillOnce(::testing::Return(::testing::ByMove(DoubleHistPtr{})));

  auto provider = std::make_shared<testing_util::MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(::testing::Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));
  return std::make_shared<storage_internal::DebugRequestMetrics>(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      std::move(server_address));
}

struct ActiveRequestEvent {
  std::int64_t delta;
  std::map<std::string, std::string> attrs;
  std::int64_t marker;
};

inline std::int64_t CurrentActiveRequests(
    std::vector<ActiveRequestEvent> const& events) {
  std::int64_t total = 0;
  for (ActiveRequestEvent const& e : events) {
    total += e.delta;
  }
  return total;
}

class RecordingUpDownCounter
    : public opentelemetry::metrics::UpDownCounter<std::int64_t> {
 public:
  explicit RecordingUpDownCounter(std::vector<ActiveRequestEvent>* events)
      : events_(events) {}
  void Add(std::int64_t) noexcept override {
    ADD_FAILURE() << "Unexpected 1-arg UpDownCounter::Add";
  }
  void Add(std::int64_t,
           opentelemetry::context::Context const&) noexcept override {
    ADD_FAILURE() << "Unexpected 2-arg UpDownCounter::Add";
  }
  void Add(std::int64_t,
           opentelemetry::common::KeyValueIterable const&) noexcept override {
    ADD_FAILURE() << "Unexpected 2-arg UpDownCounter::Add (no context)";
  }
  void Add(std::int64_t value,  // NOLINT(bugprone-exception-escape)
           opentelemetry::common::KeyValueIterable const& kv,
           opentelemetry::context::Context const& ctx) noexcept override {
    events_->push_back(ActiveRequestEvent{value, ExtractStringMetricAttrs(kv),
                                          ExtractContextMarker(ctx)});
  }

 private:
  std::vector<ActiveRequestEvent>* events_;
};

/// Builds a `DebugRequestMetrics` recording `gcp.storage.client.request.active`
/// increments/decrements into @p events (must outlive the returned recorder).
/// Not synchronized; callers must serialize updates and reads of @p events.
inline std::shared_ptr<storage_internal::DebugRequestMetrics>
MakeActiveRequestDebugMetrics(std::vector<ActiveRequestEvent>* events,
                              std::string server_address) {
  using DoubleHistPtr = opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::Histogram<double>>;
  using UpDownCounterPtr = opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::UpDownCounter<std::int64_t>>;

  auto meter = std::make_shared<testing_util::MockMeter>();
  EXPECT_CALL(*meter, CreateInt64UpDownCounter(
                          opentelemetry::nostd::string_view(
                              "gcp.storage.client.request.active"),
                          ::testing::_, ::testing::Eq("{request}")))
      .WillOnce(::testing::Return(::testing::ByMove(
          UpDownCounterPtr(new RecordingUpDownCounter(events)))));
  EXPECT_CALL(*meter,
              CreateDoubleHistogram(::testing::_, ::testing::_, ::testing::_))
      .Times(2)
      .WillRepeatedly([] { return DoubleHistPtr{}; });

  auto provider = std::make_shared<testing_util::MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(::testing::Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));
  return std::make_shared<storage_internal::DebugRequestMetrics>(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      std::move(server_address));
}

inline std::string UniqueMetricsTestAuthority(std::string_view prefix) {
  static std::atomic<std::uint64_t> counter{0};
  return std::string(prefix) + "-" +
         std::to_string(counter.fetch_add(1, std::memory_order_relaxed)) +
         ".example.com";
}

template <typename SdkMeterProvider>
class ScopedMeterProviderShutdown {
 public:
  explicit ScopedMeterProviderShutdown(
      std::shared_ptr<opentelemetry::metrics::MeterProvider> provider)
      : provider_(std::move(provider)) {}
  ScopedMeterProviderShutdown(ScopedMeterProviderShutdown const&) = delete;
  ScopedMeterProviderShutdown& operator=(ScopedMeterProviderShutdown const&) =
      delete;
  ~ScopedMeterProviderShutdown() {
    if (!provider_) return;
    static_cast<SdkMeterProvider*>(provider_.get())->Shutdown();
  }

  std::shared_ptr<opentelemetry::metrics::MeterProvider> const& provider()
      const {
    return provider_;
  }

 private:
  std::shared_ptr<opentelemetry::metrics::MeterProvider> provider_;
};

/// Installs a global OpenTelemetry `MeterProvider` for the lifetime of this
/// object and restores the previous provider on destruction.
class ScopedGlobalMeterProvider {
 public:
  explicit ScopedGlobalMeterProvider(
      opentelemetry::nostd::shared_ptr<
          opentelemetry::metrics::MeterProvider> const& next)
      : prev_(opentelemetry::metrics::Provider::GetMeterProvider()) {
    opentelemetry::metrics::Provider::SetMeterProvider(next);
  }
  ~ScopedGlobalMeterProvider() {
    opentelemetry::metrics::Provider::SetMeterProvider(prev_);
  }
  ScopedGlobalMeterProvider(ScopedGlobalMeterProvider const&) = delete;
  ScopedGlobalMeterProvider& operator=(ScopedGlobalMeterProvider const&) =
      delete;

 private:
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider> prev_;
};

/// Builds a `MeterProvider` whose meter wires @p auth_hist to
/// `gcp.storage.client.auth.credential_refresh.duration` and returns null
/// instruments for other metrics.
inline opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
MakeProviderWithAuthHistogram(
    std::unique_ptr<::testing::StrictMock<testing_util::MockHistogram<double>>>
        auth_hist) {
  using DoubleHistPtr = opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::Histogram<double>>;
  using UInt64HistPtr = opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::Histogram<std::uint64_t>>;
  using UInt64CounterPtr = opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::Counter<std::uint64_t>>;
  using Int64UpDownPtr = opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::UpDownCounter<std::int64_t>>;

  auto meter = std::make_shared<::testing::NiceMock<testing_util::MockMeter>>();
  ON_CALL(*meter, CreateUInt64Counter)
      .WillByDefault(
          [](opentelemetry::nostd::string_view,
             opentelemetry::nostd::string_view,
             opentelemetry::nostd::string_view) { return UInt64CounterPtr{}; });
  ON_CALL(*meter, CreateInt64UpDownCounter)
      .WillByDefault(
          [](opentelemetry::nostd::string_view,
             opentelemetry::nostd::string_view,
             opentelemetry::nostd::string_view) { return Int64UpDownPtr{}; });
  EXPECT_CALL(*meter,
              CreateDoubleHistogram(::testing::_, ::testing::_, ::testing::_))
      .WillRepeatedly(
          [](opentelemetry::nostd::string_view,
             opentelemetry::nostd::string_view,
             opentelemetry::nostd::string_view) { return DoubleHistPtr{}; });
  ON_CALL(*meter, CreateUInt64Histogram)
      .WillByDefault(
          [](opentelemetry::nostd::string_view,
             opentelemetry::nostd::string_view,
             opentelemetry::nostd::string_view) { return UInt64HistPtr{}; });
  EXPECT_CALL(*meter,
              CreateDoubleHistogram(
                  opentelemetry::nostd::string_view(
                      "gcp.storage.client.auth.credential_refresh.duration"),
                  ::testing::_, ::testing::_))
      .WillOnce(::testing::Return(
          ::testing::ByMove(DoubleHistPtr(auth_hist.release()))));

  auto provider = std::make_shared<testing_util::MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillRepeatedly(::testing::Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));
  return opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::MeterProvider>(provider);
}

}  // namespace testing
}  // namespace storage
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_TESTING_METRICS_TEST_UTILS_H
