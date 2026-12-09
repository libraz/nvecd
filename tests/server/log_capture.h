/**
 * @file log_capture.h
 * @brief Capture the default logger's lines in a test
 */

#pragma once

#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>

#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace nvecd::test {

/// Sends the default logger's lines to an in-memory stream until destroyed, then restores the previous logger.
class DefaultLoggerSwap {
 public:
  DefaultLoggerSwap()
      : previous_(spdlog::default_logger()),
        logger_(
            std::make_shared<spdlog::logger>("captured", std::make_shared<spdlog::sinks::ostream_sink_mt>(output_))) {
    logger_->set_pattern("%v");
    spdlog::set_default_logger(logger_);
  }
  // set_default_logger keeps the replaced logger registered; drop it so flush_all never reaches the freed stream.
  ~DefaultLoggerSwap() {
    spdlog::set_default_logger(previous_);
    spdlog::drop(logger_->name());
  }
  DefaultLoggerSwap(const DefaultLoggerSwap&) = delete;
  DefaultLoggerSwap& operator=(const DefaultLoggerSwap&) = delete;
  DefaultLoggerSwap(DefaultLoggerSwap&&) = delete;
  DefaultLoggerSwap& operator=(DefaultLoggerSwap&&) = delete;

  /// Everything logged so far.
  std::string Logged() {
    logger_->flush();
    return output_.str();
  }

  /// The lines logged so far that contain @p needle.
  std::vector<std::string> LinesWith(std::string_view needle) {
    std::vector<std::string> found;
    std::istringstream lines(Logged());
    std::string line;
    while (std::getline(lines, line)) {
      if (line.find(needle) != std::string::npos) {
        found.push_back(line);
      }
    }
    return found;
  }

 private:
  std::ostringstream output_;
  std::shared_ptr<spdlog::logger> previous_;
  std::shared_ptr<spdlog::logger> logger_;
};

}  // namespace nvecd::test
