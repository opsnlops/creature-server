#include <functional>
#include <set>
#include <stdexcept>

#include <gtest/gtest.h>
#include <opentelemetry/exporters/memory/in_memory_span_exporter.h>
#include <opentelemetry/sdk/trace/simple_processor.h>
#include <opentelemetry/sdk/trace/tracer_provider.h>

#include "server/config/Configuration.h"
#include "server/eventloop/eventloop.h"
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
