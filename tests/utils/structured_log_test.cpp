#include "utils/structured_log.h"

#include <gtest/gtest.h>
#include <spdlog/sinks/ostream_sink.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <regex>
#include <sstream>
#include <string>

namespace {

/// Allocations made through operator new on this thread, for the level-gate test.
thread_local size_t allocations_on_this_thread = 0;

}  // namespace

void* operator new(size_t size) {
  ++allocations_on_this_thread;
  if (void* block = std::malloc(size == 0 ? 1 : size)) {
    return block;
  }
  throw std::bad_alloc();
}
void* operator new[](size_t size) {
  return ::operator new(size);
}
void operator delete(void* block) noexcept {
  std::free(block);
}
void operator delete[](void* block) noexcept {
  std::free(block);
}
void operator delete(void* block, size_t /*size*/) noexcept {
  std::free(block);
}
void operator delete[](void* block, size_t /*size*/) noexcept {
  std::free(block);
}

namespace nvecd::utils {
namespace {

class StructuredLogTest : public ::testing::Test {
 protected:
  void SetUp() override {
    previous_logger_ = spdlog::default_logger();
    sink_ = std::make_shared<spdlog::sinks::ostream_sink_mt>(output_);
    logger_ = std::make_shared<spdlog::logger>("structured-log-test", sink_);
    logger_->set_pattern("%v");
    spdlog::set_default_logger(logger_);
  }

  void TearDown() override {
    spdlog::set_default_logger(previous_logger_);
    // set_default_logger leaves the replaced logger registered; a later flush_all would write into output_.
    spdlog::drop(logger_->name());
    StructuredLog::SetFormat(LogFormat::JSON);
  }

  std::ostringstream output_;
  std::shared_ptr<spdlog::sinks::ostream_sink_mt> sink_;
  std::shared_ptr<spdlog::logger> logger_;
  std::shared_ptr<spdlog::logger> previous_logger_;
};

TEST_F(StructuredLogTest, ParseErrorsLogOnlyTheCommandVerb) {
  LogCommandParseError("AUTH super-secret\r\x01", "malformed");
  logger_->flush();
  const std::string logged = output_.str();
  EXPECT_NE(logged.find("AUTH"), std::string::npos);
  EXPECT_EQ(logged.find("super-secret"), std::string::npos);
}

TEST_F(StructuredLogTest, TextFieldsQuoteAndEscapeAllControlAndBackslashCharacters) {
  StructuredLog::SetFormat(LogFormat::TEXT);
  StructuredLog().Event(LogEvent("escape")).Field(kLogFieldValue, std::string("a\rb\tc\\d")).Info();
  logger_->flush();
  EXPECT_NE(output_.str().find("value=\"a\\rb\\tc\\\\d\""), std::string::npos);
}

TEST_F(StructuredLogTest, JsonFieldsEscapeQuotesBackslashesAndShorthandControlCharacters) {
  StructuredLog().Event(LogEvent("escape")).Field(kLogFieldValue, std::string("q\"b\\n\nt\tr\rf\fbs\b")).Info();
  logger_->flush();
  const std::string logged = output_.str();
  EXPECT_NE(logged.find(R"("value":"q\"b\\n\nt\tr\rf\fbs\b")"), std::string::npos) << logged;
  // No raw control byte may survive into the payload: an unescaped newline
  // would split one record into two log lines, and the sink appends exactly
  // one newline of its own.
  EXPECT_EQ(std::count(logged.begin(), logged.end(), '\n'), 1);
  EXPECT_EQ(logged.find('\t'), std::string::npos);
  EXPECT_EQ(logged.find('\r'), std::string::npos);
}

TEST_F(StructuredLogTest, JsonEscapesRemainingControlBytesAsUnicodeEscapes) {
  StructuredLog().Event(LogEvent("escape")).Field(kLogFieldValue, std::string("\x01\x0e\x1f")).Info();
  logger_->flush();
  const std::string logged = output_.str();
  EXPECT_NE(logged.find(R"("value":"\u0001\u000e\u001f")"), std::string::npos) << logged;
}

TEST_F(StructuredLogTest, JsonPassesMultiByteUtf8BytesThroughUnescaped) {
  // Bytes at or above 0x80 are not control characters and must be emitted
  // verbatim so multi-byte UTF-8 survives the JSON encoding intact.
  const std::string value = "\xe6\x97\xa5\xc3\xa9";
  StructuredLog().Event(LogEvent("escape")).Field(kLogFieldValue, value).Info();
  logger_->flush();
  const std::string logged = output_.str();
  EXPECT_NE(logged.find("\"value\":\"" + value + "\""), std::string::npos) << logged;
  EXPECT_EQ(logged.find("\\u00"), std::string::npos) << logged;
}

TEST_F(StructuredLogTest, JsonEscapesEventAndMessageFields) {
  // The event name and message go through the same escaper as field values;
  // an unescaped quote there would break the surrounding JSON object.
  StructuredLog().Event(LogEvent("ev\"ent")).Message("mes\\sage\nline").Info();
  logger_->flush();
  const std::string logged = output_.str();
  EXPECT_NE(logged.find(R"("event":"ev\"ent","message":"mes\\sage\nline"})"), std::string::npos) << logged;
}

TEST_F(StructuredLogTest, DoubleFieldsKeepTheirSignificantDigits) {
  StructuredLog().Event(LogEvent("metric")).Field(LogField("small"), 1e-9).Field(LogField("ratio"), 0.25).Info();
  logger_->flush();
  const std::string logged = output_.str();
  EXPECT_NE(logged.find(R"("small":1e-09)"), std::string::npos) << logged;
  EXPECT_NE(logged.find(R"("ratio":0.25)"), std::string::npos) << logged;
}

TEST_F(StructuredLogTest, NonFiniteDoubleFieldsAreNullInJsonAndNamedInText) {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  StructuredLog().Event(LogEvent("metric")).Field(LogField("a"), nan).Field(LogField("b"), inf).Info();
  logger_->flush();
  const std::string json = output_.str();
  EXPECT_NE(json.find(R"("a":null,"b":null)"), std::string::npos) << json;

  output_.str("");
  StructuredLog::SetFormat(LogFormat::TEXT);
  StructuredLog().Event(LogEvent("metric")).Field(LogField("b"), inf).Info();
  logger_->flush();
  EXPECT_NE(output_.str().find("b=inf"), std::string::npos) << output_.str();
}

TEST_F(StructuredLogTest, TypeAndClientIpAreWrittenWhereCalled) {
  StructuredLog().Event(kLogServerWarning).Operation(kLogOpAccept).Type(kLogTimeoutReached).ClientIp("").Warn();
  logger_->flush();
  const std::string logged = output_.str();
  EXPECT_NE(logged.find(R"("event":"server_warning","operation":"accept","type":"timeout_reached",)"
                        R"("client_ip":"<unknown>"})"),
            std::string::npos)
      << logged;

  output_.str("");
  StructuredLog().Event(kLogServerWarning).ClientIp("10.0.0.1").Warn();
  logger_->flush();
  EXPECT_NE(output_.str().find(R"("client_ip":"10.0.0.1")"), std::string::npos) << output_.str();
}

TEST_F(StructuredLogTest, OperationComponentAndListenerWriteTheirKeysWhereCalled) {
  StructuredLog().Event(kLogServerError).Operation(kLogOpAccept).Field(kLogFieldError, "x").Error();
  StructuredLog().Event(kLogComponentStarted).Component(kLogComponentThreadPool).Info();
  StructuredLog().Event(kLogListenerStarted).Listener(kLogListenerTcp).Field(kLogFieldPort, uint64_t{11017}).Info();
  logger_->flush();
  const std::string json = output_.str();
  EXPECT_NE(json.find(R"("event":"server_error","operation":"accept","error":"x"})"), std::string::npos) << json;
  EXPECT_NE(json.find(R"("event":"component_started","component":"thread_pool"})"), std::string::npos) << json;
  EXPECT_NE(json.find(R"("event":"listener_started","listener":"tcp","port":11017})"), std::string::npos) << json;

  output_.str("");
  StructuredLog::SetFormat(LogFormat::TEXT);
  StructuredLog().Event(kLogServerError).Operation(kLogOpAccept).Info();
  StructuredLog().Event(kLogComponentStarted).Component(kLogComponentThreadPool).Info();
  StructuredLog().Event(kLogListenerStarted).Listener(kLogListenerTcp).Info();
  logger_->flush();
  const std::string text = output_.str();
  EXPECT_NE(text.find("event=server_error operation=accept"), std::string::npos) << text;
  EXPECT_NE(text.find("event=component_started component=thread_pool"), std::string::npos) << text;
  EXPECT_NE(text.find("event=listener_started listener=tcp"), std::string::npos) << text;
}

TEST_F(StructuredLogTest, JsonLineLeadsWithTimeAndLevelBeforeTheEvent) {
  StructuredLog().Event(LogEvent("e")).Message("m").Warn();
  logger_->flush();
  static const std::regex kLine(
      R"(\{"time":"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}[+-]\d{2}:\d{2}","level":"warn","event":"e","message":"m"\}\n)");
  EXPECT_TRUE(std::regex_match(output_.str(), kLine)) << output_.str();
}

TEST_F(StructuredLogTest, EachExitWritesItsLoggingLevelWord) {
  logger_->set_level(spdlog::level::trace);
  StructuredLog().Event(LogEvent("e")).Debug();
  StructuredLog().Event(LogEvent("e")).Info();
  StructuredLog().Event(LogEvent("e")).Warn();
  StructuredLog().Event(LogEvent("e")).Error();
  logger_->flush();
  const std::string logged = output_.str();
  for (const char* word : {"debug", "info", "warn", "error"}) {
    EXPECT_NE(logged.find(std::string(R"(","level":")") + word + R"(","event":"e"})"), std::string::npos)
        << word << "\n"
        << logged;
  }
}

TEST_F(StructuredLogTest, ALineBelowTheLevelBuildsNoString) {
  logger_->set_level(spdlog::level::info);
  const std::string long_value(128, 'v');
  StructuredLog dropped;
  dropped.Event(LogEvent("e")).Message(long_value).Field(LogField("f"), long_value);
  StructuredLog written;
  written.Event(LogEvent("e")).Message(long_value).Field(LogField("f"), long_value);

  const size_t before_dropped = allocations_on_this_thread;
  dropped.Debug();
  const size_t dropped_allocations = allocations_on_this_thread - before_dropped;
  const size_t before_written = allocations_on_this_thread;
  written.Info();
  const size_t written_allocations = allocations_on_this_thread - before_written;

  EXPECT_EQ(dropped_allocations, 0U);
  EXPECT_GT(written_allocations, 0U) << "the count must see the string a written line builds";
  logger_->flush();
  EXPECT_EQ(output_.str().find(R"("level":"debug")"), std::string::npos) << output_.str();
}

TEST_F(StructuredLogTest, TextLineCarriesNoTimeOrLevelOfItsOwn) {
  StructuredLog::SetFormat(LogFormat::TEXT);
  StructuredLog().Event(LogEvent("e")).Warn();
  logger_->flush();
  EXPECT_EQ(output_.str(), "event=e\n");
}

}  // namespace
}  // namespace nvecd::utils
