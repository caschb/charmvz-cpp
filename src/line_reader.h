#pragma once
#include "zstr.hpp"
#include <condition_variable>
#include <cstring>
#include <deque>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace charmvz {

// Reads a (possibly gzipped) log line by line, decompressing on a second
// thread. Inflating is about a seventh of a conversion's CPU time and needs
// nothing from the parser, so it runs ahead of it into a bounded queue of
// blocks. getline() behaves as std::getline does on the stream: a final line
// without a newline is returned, and a read error is rethrown to the caller.
class LineReader {
public:
  explicit LineReader(const std::string &path)
      : stream_(path), worker_([this] { fill(); }) {}

  ~LineReader() {
    {
      std::lock_guard lock(mutex_);
      abandoned_ = true;
    }
    space_.notify_all();
    worker_.join();
  }

  LineReader(const LineReader &) = delete;
  auto operator=(const LineReader &) -> LineReader & = delete;

  auto getline(std::string &line) -> bool {
    line.clear();
    bool any = false;
    while (true) {
      if (position_ == block_.size() && !next_block())
        return any;
      any = true;
      const char *begin = block_.data() + position_;
      const std::size_t left = block_.size() - position_;
      const auto *newline =
          static_cast<const char *>(std::memchr(begin, '\n', left));
      if (newline == nullptr) {
        line.append(begin, left);
        position_ = block_.size();
        continue;
      }
      line.append(begin, static_cast<std::size_t>(newline - begin));
      position_ += static_cast<std::size_t>(newline - begin) + 1;
      return true;
    }
  }

private:
  static constexpr std::size_t kBlockBytes = std::size_t{1} << 20;
  static constexpr std::size_t kQueuedBlocks = 4;

  // TODO: fail on a truncated gzip log. A stream that ends before the gzip
  // trailer reaches this loop as a plain end of input, so a log cut short (for
  // example by an interrupted copy) is converted into tables with fewer rows
  // and only the parser's warnings about unfinished records. Seen on
  // 2026-12-12 with two truncated ChaNGa logs; `gzip -t` rejects both.
  void fill() {
    try {
      while (true) {
        std::string block(kBlockBytes, '\0');
        stream_.read(block.data(), static_cast<std::streamsize>(block.size()));
        block.resize(static_cast<std::size_t>(stream_.gcount()));
        if (block.empty())
          break;
        std::unique_lock lock(mutex_);
        space_.wait(lock, [this] {
          return abandoned_ || blocks_.size() < kQueuedBlocks;
        });
        if (abandoned_)
          return;
        blocks_.push_back(std::move(block));
        lock.unlock();
        data_.notify_one();
      }
    } catch (...) {
      std::lock_guard lock(mutex_);
      error_ = std::current_exception();
    }
    {
      std::lock_guard lock(mutex_);
      done_ = true;
    }
    data_.notify_one();
  }

  // False at end of input. Blocks read before an error are still delivered;
  // the error surfaces where the stream's own getline would have thrown.
  auto next_block() -> bool {
    std::unique_lock lock(mutex_);
    data_.wait(lock, [this] { return done_ || !blocks_.empty(); });
    if (blocks_.empty()) {
      if (error_)
        std::rethrow_exception(std::exchange(error_, nullptr));
      return false;
    }
    block_ = std::move(blocks_.front());
    blocks_.pop_front();
    position_ = 0;
    lock.unlock();
    space_.notify_one();
    return true;
  }

  zstr::ifstream stream_;
  std::mutex mutex_;
  std::condition_variable data_;
  std::condition_variable space_;
  std::deque<std::string> blocks_;
  std::exception_ptr error_;
  bool done_ = false;
  bool abandoned_ = false;
  std::string block_;
  std::size_t position_ = 0;
  // Last: it starts running as soon as it is constructed.
  std::thread worker_;
};

} // namespace charmvz
