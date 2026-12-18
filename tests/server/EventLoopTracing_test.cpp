#include <cstdlib>
#include <functional>
#include <optional>
#include <set>
#include <stdexcept>

#include <gtest/gtest.h>
#include <opentelemetry/exporters/memory/in_memory_span_exporter.h>
#include <opentelemetry/sdk/trace/simple_processor.h>
#include <opentelemetry/sdk/trace/tracer_provider.h>

#include "server/config/Configuration.h"
#include "server/eventloop/eventloop.h"
#include "util/MetricReaderOptions.h"
#include "util/ObservabilityManager.h"

namespace creatures {
std::shared_ptr<SystemCounters> metrics;
std::shared_ptr<Configuration> config;
std::shared_ptr<ObservabilityManager> observability;

class EventLoopTracingTest : public ::testing::Test {
  protected:
    void SetUp() override {
        namespace sdk = opentelemetry::sdk::trace;
        auto exporter = std::make_unique<opentelemetry::exporter::memory::InMemorySpanExporter>();
        data = exporter->GetData();
        provider =
            std::make_unique<sdk::TracerProvider>(std::make_unique<sdk::SimpleSpanProcessor>(std::move(exporter)));
        observability = std::make_shared<ObservabilityManager>();
        observability->tracer_ = provider->GetTracer("loop-test");
        observability->initialized_ = true;
        struct ErrorsOnly : Configuration {
            ErrorsOnly() { setEventLoopTraceSampling(0.0); }
        };
        EXPECT_DOUBLE_EQ(Configuration{}.getEventLoopTraceSampling(), 0.00005);
        config = std::make_shared<ErrorsOnly>();
    }

    void TearDown() override {
        observability.reset();
        config.reset();
    }

    // Exercise both outcomes without relying on a random draw in a unit test.
    std::shared_ptr<OperationSpan> idleTrace(bool keep) {
        auto root = observability->createSamplingSpan("CreatureService.startIdle", keep ? 1.0 : 0.0);
        root->inheritSampling(10);
        return root;
    }

    class Scheduled : public Event {
      public:
        using Work = std::function<Result<framenum_t>()>;
        Scheduled(framenum_t frame, Work work) : Event(frame), work_(std::move(work)) {}
        Result<framenum_t> execute() override { return work_(); }

      private:
        Work work_;
    };

    std::shared_ptr<opentelemetry::exporter::memory::InMemorySpanData> data;
    std::unique_ptr<opentelemetry::sdk::trace::TracerProvider> provider;
};

TEST_F(EventLoopTracingTest, DroppedIdleSuppressesDescendantsIncludingRunnerButNotNextPlayback) {
    {
        auto root = idleTrace(false);
        auto lookup = observability->createChildOperationSpan("Database.getAnimation", root);
        auto schedule = observability->createChildOperationSpan("schedule", root);
        auto session = observability->createChildOperationSpan("PlaybackSession", schedule);
        auto runner = observability->createSamplingSpan("playback_runner.execute", session, 1.0);
        ASSERT_NE(runner, nullptr);
        EXPECT_EQ(runner->getSpan(), nullptr);
        auto activity = observability->createChildOperationSpan("activity", SpanParent{session});
        auto binding = observability->createChildOperationSpan("fixture", activity);
        ASSERT_NE(binding, nullptr);
        EXPECT_EQ(binding->getSpan(), nullptr);
    }
    EXPECT_TRUE(data->GetSpans().empty());
    {
        auto play = observability->createOperationSpan("ad_hoc");
        auto session = observability->createChildOperationSpan("PlaybackSession", play);
    }
    auto spans = data->GetSpans();
    ASSERT_EQ(spans.size(), 2u);
    for (const auto &span : spans) {
        EXPECT_FALSE(span->GetAttributes().contains("SampleRate"));
    }
}

TEST_F(EventLoopTracingTest, KeptIdleWeightsAllChildrenAndKeepsOneTrace) {
    {
        auto root = idleTrace(true);
        auto dbSpan = observability->createChildOperationSpan("Database.getAnimation", root);
        auto session = observability->createChildOperationSpan("PlaybackSession", root);
        auto runner = observability->createSamplingSpan("playback_runner.execute", session, 1.0);
    }
    auto spans = data->GetSpans();
    ASSERT_EQ(spans.size(), 4u);
    for (const auto &span : spans) {
        EXPECT_EQ(span->GetTraceId(), spans.front()->GetTraceId());
        EXPECT_EQ(opentelemetry::nostd::get<int64_t>(span->GetAttributes().at("SampleRate")), 10);
    }
}

TEST_F(EventLoopTracingTest, IdleFailuresAlwaysExportOnceWithOriginalAttributesAndUnitWeight) {
    for (bool keep : {false, true}) {
        auto root = idleTrace(keep);
        {
            auto lookup = observability->createChildOperationSpan("Database.getAnimation", root);
            lookup->setAttribute("animation.id", "broken");
            lookup->setAttribute("attempt", 2);
            recordSpanError(lookup, "missing", "NotFound", ServerError::NotFound);
            lookup->setSuccess();
            if (!keep) {
                auto grandchild = observability->createChildOperationSpan("after_error", lookup);
                EXPECT_EQ(grandchild->getSpan(), nullptr);
            }
            std::shared_ptr<OperationSpan> runner =
                observability->createSamplingSpan("playback_runner.execute", root, 0.0);
            runner->setAttribute("session.id", "session-1");
            runner->recordException(std::runtime_error("playback failure"));
        }
        auto spans = data->GetSpans();
        ASSERT_EQ(spans.size(), 2u);
        for (const auto &span : spans) {
            EXPECT_EQ(span->GetStatus(), opentelemetry::trace::StatusCode::kError);
            const auto &attrs = span->GetAttributes();
            EXPECT_EQ(opentelemetry::nostd::get<int64_t>(attrs.at("SampleRate")), 1);
            if (span->GetName() == "Database.getAnimation") {
                EXPECT_EQ(opentelemetry::nostd::get<std::string>(attrs.at("animation.id")), "broken");
                EXPECT_EQ(opentelemetry::nostd::get<int64_t>(attrs.at("attempt")), 2);
                EXPECT_EQ(opentelemetry::nostd::get<int64_t>(attrs.at("error.code")), ServerError::NotFound);
            } else {
                EXPECT_EQ(span->GetName(), "playback_runner.execute");
                EXPECT_EQ(opentelemetry::nostd::get<std::string>(attrs.at("session.id")), "session-1");
                EXPECT_EQ(span->GetEvents().size(), 1u);
                if (keep) {
                    EXPECT_EQ(span->GetParentSpanId(), root->getSpan()->GetContext().span_id());
                }
            }
        }
        root.reset();
        EXPECT_EQ(data->GetSpans().size(), keep ? 1u : 0u);
    }
}

TEST(MetricReaderTest, DefaultAndExplicitIntervals) {
    using namespace std::chrono_literals;
    constexpr auto key = "OTEL_METRIC_EXPORT_INTERVAL";
    const char *existing = std::getenv(key);
    std::optional<std::string> saved;
    if (existing) {
        saved = existing;
    }
    unsetenv(key);
    EXPECT_EQ(metricReaderOptions().export_interval_millis, 5min);
    setenv(key, "60s", 1);
    EXPECT_EQ(metricReaderOptions().export_interval_millis, 60s);
    setenv(key, "120000ms", 1);
    EXPECT_EQ(metricReaderOptions().export_interval_millis, 2min);
    setenv(key, "10s", 1);
    auto options = metricReaderOptions();
    EXPECT_EQ(options.export_interval_millis, 10s);
    EXPECT_LT(options.export_timeout_millis, options.export_interval_millis);
    setenv(key, "1ms", 1);
    EXPECT_EQ(metricReaderOptions().export_interval_millis, 5min);
    setenv(key, "", 1);
    EXPECT_EQ(metricReaderOptions().export_interval_millis, 5min);
    if (saved) {
        setenv(key, saved->c_str(), 1);
    } else {
        unsetenv(key);
    }
}

TEST_F(EventLoopTracingTest, ZeroSamplingKeepsReturnedErrorsAndExceptionsOnly) {
    EventLoop loop;
    loop.scheduleEvent(std::make_shared<Scheduled>(1, [] { return framenum_t{1}; }));
    loop.scheduleEvent(
        std::make_shared<Scheduled>(2, [] { return ServerError(ServerError::InvalidData, "bad event"); }));
    loop.scheduleEvent(
        std::make_shared<Scheduled>(3, []() -> Result<framenum_t> { throw std::runtime_error("boom"); }));
    loop.scheduleEvent(std::make_shared<Scheduled>(4, []() -> Result<framenum_t> { throw 42; }));
    loop.scheduleEvent(
        std::make_shared<Scheduled>(4, [] { return ServerError(ServerError::InternalError, "another"); }));
    loop.scheduleEvent(std::make_shared<Scheduled>(5, [&loop] {
        loop.shutdown();
        return framenum_t{5};
    }));
    loop.start();
    loop.join();
    auto spans = data->GetSpans();
    ASSERT_EQ(spans.size(), 3u);
    std::set<int64_t> failedFrames;
    for (const auto &span : spans) {
        EXPECT_EQ(span->GetName(), "eventloop.frame");
        EXPECT_EQ(span->GetStatus(), opentelemetry::trace::StatusCode::kError);
        const auto &attributes = span->GetAttributes();
        auto frame = opentelemetry::nostd::get<int64_t>(attributes.at("frame.number"));
        failedFrames.insert(frame);
        const auto &kind = opentelemetry::nostd::get<std::string>(attributes.at("event.failure.kind"));
        EXPECT_EQ(opentelemetry::nostd::get<int64_t>(attributes.at("events.failed")), frame == 4 ? 2 : 1);
        EXPECT_TRUE(attributes.contains("event.type"));
        EXPECT_EQ(opentelemetry::nostd::get<int64_t>(attributes.at("events.attempted")), frame == 4 ? 2 : 1);
        EXPECT_EQ(opentelemetry::nostd::get<int64_t>(attributes.at("events.processed")), frame == 3 ? 0 : 1);
        if (frame == 2) {
            EXPECT_EQ(kind, "result");
            EXPECT_EQ(opentelemetry::nostd::get<int64_t>(attributes.at("error.code")), ServerError::InvalidData);
            EXPECT_TRUE(span->GetEvents().empty());
        } else if (frame == 3) {
            EXPECT_EQ(kind, "exception");
            ASSERT_EQ(span->GetEvents().size(), 1u);
            EXPECT_EQ(span->GetEvents().front().GetName(), "exception");
        } else {
            ASSERT_EQ(span->GetEvents().size(), 1u);
            const auto &extra = span->GetEvents().front().GetAttributes();
            const auto &secondKind = opentelemetry::nostd::get<std::string>(extra.at("event.failure.kind"));
            EXPECT_EQ((std::set<std::string>{kind, secondKind}),
                      (std::set<std::string>{"result", "unknown_exception"}));
        }
    }
    EXPECT_EQ(failedFrames, (std::set<int64_t>{2, 3, 4}));
}
} // namespace creatures
