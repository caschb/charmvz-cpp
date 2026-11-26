#include "message_verifier.h"

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <parquet/arrow/reader.h>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <compare>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace charmvz::verify {

namespace {

[[noreturn]] void fail(const std::string &what) {
  throw std::runtime_error(what);
}

constexpr int64_t kCreation = 1;
constexpr int64_t kBeginProcessing = 2;
constexpr int64_t kCreationBroadcast = 20;
constexpr int64_t kCreationMulticast = 21;

// A non-array chare writes four index values in BEGIN_PROCESSING; an array
// writes its `ndims` (LogEntry::pup in charm/src/ck-perf/trace-projections.C).
constexpr int32_t kNonArrayIndexCount = 4;
// The instance identity keeps the first six index values, as the Java reader's
// int[6] and the chare_instance table do.
constexpr int32_t kIndexSlots = 6;
constexpr std::size_t kProgressInterval = 32;

struct Creation {
  int64_t send = 0;
  int64_t send_to_enqueue = 0;
  int32_t event = 0;
  int32_t ep = 0;
  int32_t msg_idx = 0;
  int32_t msg_len = 0;
  int32_t fanout = 0;
  int32_t pe_field = 0;
  uint32_t dst_begin = 0;
  uint32_t dst_count = 0;
  int64_t kind = 0;
};

// One BEGIN_PROCESSING, reduced to what the receiver rules read. `instance` is
// a hash of the index tuple and is only filled for the thread entry method,
// the one case in which the rules compare instances.
struct Receiver {
  int64_t start = 0;
  int64_t recv = 0;
  uint64_t instance = 0;
  int32_t event = 0;
  int32_t dst = 0;
  int32_t ep = 0;
  uint8_t has_recv = 0;
  std::array<uint8_t, 3> pad{};
};
static_assert(sizeof(Receiver) == 40);

enum NullBit : uint8_t {
  kNullEnqueue = 1U << 0,
  kNullFanout = 1U << 1,
  kNullDst = 1U << 2,
  kNullRecv = 1U << 3,
  kNullExec = 1U << 4,
  kNullSendToEnqueue = 1U << 5,
  kNullEnqueueToExec = 1U << 6,
  kNullEndToEnd = 1U << 7,
};

// One message.parquet row without message_id and src_pe. NULL columns hold 0
// and set their bit, so two rows are equal exactly when the table rows are.
struct Row {
  int32_t event = 0;
  int32_t ep = 0;
  int32_t msg_idx = 0;
  int32_t msg_len = 0;
  int64_t send = 0;
  int64_t enqueue = 0;
  int32_t fanout = 0;
  int32_t dst = 0;
  int64_t recv = 0;
  int64_t exec = 0;
  int64_t send_to_enqueue = 0;
  int64_t enqueue_to_exec = 0;
  int64_t end_to_end = 0;
  uint8_t is_broadcast = 0;
  uint8_t nulls = 0;
  std::array<uint8_t, 6> pad{};

  auto operator<=>(const Row &) const = default;
};
static_assert(sizeof(Row) == 88);

// Whitespace-separated decimal integers of one log line.
class Fields {
public:
  explicit Fields(std::string_view line)
      : p_(line.data()), end_(line.data() + line.size()) {}

  // 64-bit fields wrap as the runtime's unsigned microsecond counters do, so
  // the "-1" the runtime writes for an unavailable time reads as -1.
  auto next(int64_t &value) -> bool {
    while (p_ != end_ && is_space(*p_))
      ++p_;
    if (p_ == end_)
      return false;
    bool negative = false;
    if (*p_ == '-' || *p_ == '+') {
      negative = *p_ == '-';
      ++p_;
    }
    if (p_ == end_ || *p_ < '0' || *p_ > '9')
      return false;
    uint64_t magnitude = 0;
    while (p_ != end_ && *p_ >= '0' && *p_ <= '9')
      magnitude = magnitude * 10 + static_cast<uint64_t>(*p_++ - '0');
    if (p_ != end_ && !is_space(*p_))
      return false;
    value = static_cast<int64_t>(negative ? 0 - magnitude : magnitude);
    return true;
  }

  auto next_between(int64_t low, int64_t high, int32_t &value) -> bool {
    int64_t wide = 0;
    if (!next(wide) || wide < low || wide > high)
      return false;
    value = static_cast<int32_t>(wide);
    return true;
  }

  auto next_int32(int32_t &value) -> bool {
    return next_between(INT32_MIN, INT32_MAX, value);
  }

  // The two unsigned-short indices every record starts with.
  auto next_index(int32_t &value) -> bool {
    return next_between(0, UINT16_MAX, value);
  }

private:
  static auto is_space(char c) -> bool {
    return c == ' ' || c == '\t' || c == '\r';
  }
  const char *p_;
  const char *end_;
};

// Lines of a plain or gzipped log; zlib reads both.
class LogLines {
public:
  explicit LogLines(const std::string &path)
      : path_(path), file_(gzopen(path.c_str(), "rb")), buffer_(1U << 20) {
    if (file_ == nullptr)
      fail("cannot open log " + path);
    gzbuffer(file_, 1U << 18);
  }
  ~LogLines() { gzclose(file_); }
  LogLines(const LogLines &) = delete;
  auto operator=(const LogLines &) -> LogLines & = delete;

  auto next(std::string_view &line) -> bool {
    while (true) {
      if (const void *newline =
              std::memchr(buffer_.data() + begin_, '\n', end_ - begin_)) {
        const auto *stop = static_cast<const char *>(newline);
        line = std::string_view(buffer_.data() + begin_,
                                static_cast<std::size_t>(
                                    stop - (buffer_.data() + begin_)));
        begin_ = static_cast<std::size_t>(stop - buffer_.data()) + 1;
        return true;
      }
      if (eof_) {
        if (begin_ == end_)
          return false;
        line = std::string_view(buffer_.data() + begin_, end_ - begin_);
        begin_ = end_;
        return true;
      }
      std::memmove(buffer_.data(), buffer_.data() + begin_, end_ - begin_);
      end_ -= begin_;
      begin_ = 0;
      if (end_ == buffer_.size())
        buffer_.resize(buffer_.size() * 2);
      const int got = gzread(file_, buffer_.data() + end_,
                             static_cast<unsigned>(buffer_.size() - end_));
      if (got < 0)
        fail("cannot decompress log " + path_);
      if (got == 0)
        eof_ = true;
      end_ += static_cast<std::size_t>(got);
    }
  }

private:
  std::string path_;
  gzFile file_;
  std::vector<char> buffer_;
  std::size_t begin_ = 0;
  std::size_t end_ = 0;
  bool eof_ = false;
};

struct Sts {
  // Index values a BEGIN_PROCESSING of each entry method carries; -1 for an
  // entry method the STS does not register.
  std::vector<int32_t> index_arity = std::vector<int32_t>(UINT16_MAX + 1, -1);
  int32_t papi_events = 0;
  int32_t thread_ep = -1;
};

auto read_sts(const std::filesystem::path &path) -> Sts {
  std::ifstream in(path);
  if (!in)
    fail("cannot open STS file " + path.string());
  Sts sts;
  std::unordered_map<int64_t, int64_t> ndims_of_chare;
  struct Entry {
    int64_t ep;
    int64_t chare;
    std::string name;
  };
  std::vector<Entry> entries;
  std::string line;
  while (std::getline(in, line)) {
    const std::string_view view(line);
    if (view.starts_with("TOTAL_PAPI_EVENTS ")) {
      Fields fields(view.substr(18));
      if (!fields.next_int32(sts.papi_events) || sts.papi_events < 0)
        fail("unreadable TOTAL_PAPI_EVENTS in " + path.string());
      continue;
    }
    const bool is_chare = view.starts_with("CHARE ");
    const bool is_entry = view.starts_with("ENTRY CHARE ");
    if (!is_chare && !is_entry)
      continue;
    // Names are quoted and may contain spaces; the numbers surround them.
    const auto open = view.find('"');
    const auto close = view.rfind('"');
    if (open == std::string_view::npos || close == open)
      fail("unreadable STS line: " + line);
    Fields before(view.substr(is_chare ? 6 : 12, open - (is_chare ? 6 : 12)));
    Fields after(view.substr(close + 1));
    int64_t id = 0;
    int64_t value = 0;
    if (!before.next(id) || !after.next(value))
      fail("unreadable STS line: " + line);
    if (is_chare) {
      ndims_of_chare[id] = value;
    } else {
      entries.push_back(
          {id, value, std::string(view.substr(open + 1, close - open - 1))});
    }
  }
  for (const auto &entry : entries) {
    const auto chare = ndims_of_chare.find(entry.chare);
    if (chare == ndims_of_chare.end() || entry.ep < 0 || entry.ep > UINT16_MAX)
      fail("STS entry method " + std::to_string(entry.ep) +
           " cannot be resolved to a registered chare");
    sts.index_arity[static_cast<std::size_t>(entry.ep)] =
        chare->second >= 1 ? static_cast<int32_t>(chare->second)
                           : kNonArrayIndexCount;
    if (sts.thread_ep < 0 && entry.name == "dummy_thread_ep")
      sts.thread_ep = static_cast<int32_t>(entry.ep);
  }
  return sts;
}

// A `.projrc` supplies a clock reference only if it carries the start key
// (contract section 3); its value plays no part in any message column.
auto has_clock_reference(const std::filesystem::path &path) -> bool {
  if (path.empty())
    return false;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    const std::string_view view(line);
    const auto start = view.find_first_not_of(" \t");
    if (start == std::string_view::npos ||
        !view.substr(start).starts_with("RC_GLOBAL_START_TIME"))
      continue;
    Fields fields(view.substr(start + 20));
    int64_t value = 0;
    if (fields.next(value))
      return true;
  }
  return false;
}

struct LogFile {
  int32_t pe;
  std::string path;
};

struct TraceFiles {
  std::filesystem::path sts;
  std::filesystem::path projrc;
  std::vector<LogFile> logs;
};

auto discover(const std::filesystem::path &trace_dir) -> TraceFiles {
  if (!std::filesystem::is_directory(trace_dir))
    fail(trace_dir.string() + " is not a directory");
  TraceFiles files;
  static const std::regex log_name{R"(.*\.(\d+)\.log(\.gz)?$)"};
  for (const auto &entry : std::filesystem::directory_iterator{trace_dir}) {
    const std::string name = entry.path().filename().string();
    const std::string extension = entry.path().extension().string();
    std::smatch match;
    if (extension == ".sts") {
      if (!files.sts.empty())
        fail("more than one .sts file in " + trace_dir.string());
      files.sts = entry.path();
    } else if (extension == ".projrc") {
      if (!files.projrc.empty())
        fail("more than one .projrc file in " + trace_dir.string());
      files.projrc = entry.path();
    } else if (std::regex_match(name, match, log_name)) {
      files.logs.push_back({std::stoi(match[1]), entry.path().string()});
    }
  }
  if (files.sts.empty())
    fail("no .sts file in " + trace_dir.string());
  if (files.logs.empty())
    fail("no per-PE log in " + trace_dir.string());
  std::sort(files.logs.begin(), files.logs.end(),
            [](const LogFile &a, const LogFile &b) { return a.pe < b.pe; });
  for (std::size_t i = 1; i < files.logs.size(); ++i) {
    if (files.logs[i].pe == files.logs[i - 1].pe)
      fail("PE " + std::to_string(files.logs[i].pe) + " has two logs");
  }
  return files;
}

// Append-only scratch of zstd blocks. The file has no name once it is open,
// so it disappears with the process however the verification ends.
class BlockFile {
public:
  struct Block {
    uint64_t offset;
    uint32_t stored;
    uint32_t raw;
  };

  BlockFile(const std::filesystem::path &dir, uint64_t limit) : limit_(limit) {
    const auto parent =
        dir.empty() ? std::filesystem::temp_directory_path() : dir;
    std::string name = (parent / "charmvz-verify-XXXXXX").string();
    fd_ = mkstemp(name.data());
    if (fd_ < 0)
      fail("cannot create a scratch file in " + parent.string());
    ::unlink(name.c_str());
  }
  ~BlockFile() { ::close(fd_); }
  BlockFile(const BlockFile &) = delete;
  auto operator=(const BlockFile &) -> BlockFile & = delete;

  auto append(const std::vector<char> &raw) -> Block {
    thread_local std::vector<char> packed;
    packed.resize(ZSTD_compressBound(raw.size()));
    const std::size_t stored =
        ZSTD_compress(packed.data(), packed.size(), raw.data(), raw.size(), 3);
    if (ZSTD_isError(stored) != 0U)
      fail("scratch compression failed");
    uint64_t offset = 0;
    {
      const std::lock_guard lock(mutex_);
      if (limit_ != 0 && size_ + stored > limit_)
        fail("the scratch partition exceeds its limit of " +
             std::to_string(limit_) + " bytes");
      offset = size_;
      size_ += stored;
    }
    std::size_t done = 0;
    while (done < stored) {
      const ssize_t wrote = ::pwrite(fd_, packed.data() + done, stored - done,
                                     static_cast<off_t>(offset + done));
      if (wrote <= 0)
        fail("cannot write the scratch partition");
      done += static_cast<std::size_t>(wrote);
    }
    return {offset, static_cast<uint32_t>(stored),
            static_cast<uint32_t>(raw.size())};
  }

  void read(const Block &block, std::vector<char> &raw) const {
    std::vector<char> packed(block.stored);
    std::size_t done = 0;
    while (done < packed.size()) {
      const ssize_t got = ::pread(fd_, packed.data() + done,
                                  packed.size() - done,
                                  static_cast<off_t>(block.offset + done));
      if (got <= 0)
        fail("cannot read the scratch partition");
      done += static_cast<std::size_t>(got);
    }
    raw.resize(block.raw);
    const std::size_t restored = ZSTD_decompress(raw.data(), raw.size(),
                                                 packed.data(), packed.size());
    if (ZSTD_isError(restored) != 0U || restored != raw.size())
      fail("the scratch partition is corrupt");
  }

  [[nodiscard]] auto bytes() const -> uint64_t { return size_; }

private:
  int fd_ = -1;
  uint64_t limit_;
  uint64_t size_ = 0;
  std::mutex mutex_;
};

// Records partitioned into buckets on disk. A block stores its records byte
// plane by byte plane, which is what lets zstd see that most bytes of
// neighbouring records agree.
template <class T> class BucketStore {
  static_assert(std::is_trivially_copyable_v<T>);

public:
  BucketStore(BlockFile &file, std::size_t buckets, std::size_t block_records)
      : file_(file), buckets_(std::make_unique<Bucket[]>(buckets)),
        count_(buckets), block_records_(block_records) {
    if (block_records_ == 0) {
      constexpr std::size_t resident_bytes = 256U << 20;
      block_records_ =
          std::clamp<std::size_t>(resident_bytes / sizeof(T) /
                                      std::max<std::size_t>(1, buckets),
                                  512, 32768);
    }
  }

  void push(std::size_t bucket, const T &record) {
    Bucket &target = buckets_[bucket];
    const std::lock_guard lock(target.mutex);
    if (target.pending.empty())
      target.pending.reserve(block_records_);
    target.pending.push_back(record);
    ++target.records;
    if (target.pending.size() == block_records_)
      flush(target);
  }

  void finish() {
    for (std::size_t i = 0; i < count_; ++i) {
      Bucket &target = buckets_[i];
      if (!target.pending.empty())
        flush(target);
      std::vector<T>().swap(target.pending);
    }
  }

  [[nodiscard]] auto take(std::size_t bucket) const -> std::vector<T> {
    const Bucket &source = buckets_[bucket];
    std::vector<T> records(source.records);
    std::vector<char> planes;
    std::size_t filled = 0;
    for (const auto &block : source.blocks) {
      file_.read(block, planes);
      const std::size_t n = planes.size() / sizeof(T);
      auto *out = reinterpret_cast<char *>(records.data() + filled);
      for (std::size_t plane = 0; plane < sizeof(T); ++plane) {
        const char *in = planes.data() + plane * n;
        for (std::size_t i = 0; i < n; ++i)
          out[i * sizeof(T) + plane] = in[i];
      }
      filled += n;
    }
    return records;
  }

private:
  struct Bucket {
    std::mutex mutex;
    std::vector<T> pending;
    std::vector<BlockFile::Block> blocks;
    uint64_t records = 0;
  };

  void flush(Bucket &target) {
    thread_local std::vector<char> planes;
    const std::size_t n = target.pending.size();
    planes.resize(n * sizeof(T));
    const auto *in = reinterpret_cast<const char *>(target.pending.data());
    for (std::size_t plane = 0; plane < sizeof(T); ++plane) {
      char *out = planes.data() + plane * n;
      for (std::size_t i = 0; i < n; ++i)
        out[i] = in[i * sizeof(T) + plane];
    }
    target.blocks.push_back(file_.append(planes));
    target.pending.clear();
  }

  BlockFile &file_;
  std::unique_ptr<Bucket[]> buckets_;
  std::size_t count_;
  std::size_t block_records_;
};

auto mix(uint64_t hash, uint64_t value) -> uint64_t {
  uint64_t z = hash + value + 0x9e3779b97f4a7c15ULL;
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}

struct PartitionTally {
  int64_t begin_processing = 0;
  int64_t malformed = 0;
  int64_t without_source_log = 0;
};

// Pass 1 for one log: every BEGIN_PROCESSING goes to the bucket of the PE its
// `pe` field names, the only PE whose creations it can be a receiver of.
void partition_log(const LogFile &log, const Sts &sts,
                   const std::unordered_map<int32_t, std::size_t> &bucket_of,
                   BucketStore<Receiver> &store, PartitionTally &tally) {
  LogLines lines(log.path);
  std::string_view line;
  while (lines.next(line)) {
    if (line.size() < 2 || line[0] != '2' || line[1] != ' ')
      continue;
    Fields fields(line);
    int64_t type = 0;
    int32_t msg_idx = 0;
    int32_t ep = 0;
    int32_t event = 0;
    int32_t src = 0;
    int32_t msg_len = 0;
    int64_t start = 0;
    int64_t recv = 0;
    if (!fields.next(type) || !fields.next_index(msg_idx) ||
        !fields.next_index(ep) || !fields.next(start) ||
        !fields.next_int32(event) || !fields.next_int32(src) ||
        !fields.next_int32(msg_len) || !fields.next(recv)) {
      ++tally.malformed;
      continue;
    }
    const int32_t arity = sts.index_arity[static_cast<std::size_t>(ep)];
    if (arity < 0)
      fail("BEGIN_PROCESSING in " + log.path + " names entry method " +
           std::to_string(ep) +
           ", which the STS does not register; the converter refuses such a "
           "trace");
    // The record counts only if the rest of it is there: a line cut off
    // inside the index, CPU-time or PAPI fields is a truncated record.
    uint64_t instance = 0;
    bool complete = true;
    for (int32_t i = 0; i < arity + 1 + sts.papi_events && complete; ++i) {
      int64_t value = 0;
      complete = fields.next(value);
      if (complete && i < arity && i < kIndexSlots)
        instance = mix(instance, static_cast<uint64_t>(value));
    }
    if (!complete) {
      ++tally.malformed;
      continue;
    }
    ++tally.begin_processing;
    const auto bucket = bucket_of.find(src);
    if (bucket == bucket_of.end()) {
      ++tally.without_source_log;
      continue;
    }
    Receiver receiver;
    receiver.start = start;
    receiver.has_recv = recv == -1 ? 0 : 1;
    receiver.recv = recv == -1 ? 0 : recv;
    receiver.instance = ep == sts.thread_ep ? instance : 0;
    receiver.event = event;
    receiver.dst = log.pe;
    receiver.ep = ep;
    store.push(bucket->second, receiver);
  }
}

struct SourceTally {
  int64_t unicast_creations = 0;
  int64_t broadcast_creations = 0;
  int64_t multicast_creations = 0;
  int64_t multicasts_without_destinations = 0;
  int64_t creation_bytes = 0;
  int64_t malformed_creations = 0;
  int64_t foreign_pe_field = 0;
  int64_t resolved = 0;
  int64_t ambiguous = 0;
  int64_t unmatched_multicast_destinations = 0;
  int64_t unmatched_unicasts = 0;
  int64_t broadcast_rows = 0;
  int64_t multi_pe_unicasts = 0;
  int64_t folded_thread_resumes = 0;
  int64_t receivers_outside_multicast = 0;
  int64_t same_pe_before_creation = 0;
  int64_t earliest_ties = 0;
};

// Everything known about one source PE: its raw creations, the receivers that
// name it, and the rows the contract derives from the two.
struct Source {
  int32_t pe = 0;
  bool has_log = false;
  std::vector<Creation> creations;
  std::vector<int32_t> destinations;
  std::vector<Receiver> receivers;
  std::vector<Row> expected;
  SourceTally tally;
};

void read_creations(const LogFile &log, Source &source) {
  LogLines lines(log.path);
  std::string_view line;
  while (lines.next(line)) {
    if (line.size() < 2 || (line[0] != '1' && line[0] != '2'))
      continue;
    Fields fields(line);
    int64_t type = 0;
    if (!fields.next(type) ||
        (type != kCreation && type != kCreationBroadcast &&
         type != kCreationMulticast))
      continue;
    Creation creation;
    creation.kind = type;
    bool complete =
        fields.next_index(creation.msg_idx) && fields.next_index(creation.ep) &&
        fields.next(creation.send) && fields.next_int32(creation.event) &&
        fields.next_int32(creation.pe_field) &&
        fields.next_int32(creation.msg_len) &&
        fields.next(creation.send_to_enqueue);
    if (complete && type == kCreationBroadcast)
      complete = fields.next_int32(creation.fanout);
    if (complete && type == kCreationMulticast) {
      int32_t count = 0;
      complete = fields.next_int32(count) && count >= 0;
      creation.dst_begin = static_cast<uint32_t>(source.destinations.size());
      for (int32_t i = 0; i < count && complete; ++i) {
        int32_t dst = 0;
        complete = fields.next_int32(dst);
        source.destinations.push_back(dst);
      }
      if (complete) {
        creation.dst_count = static_cast<uint32_t>(count);
      } else {
        source.destinations.resize(creation.dst_begin);
      }
    }
    if (!complete) {
      ++source.tally.malformed_creations;
      continue;
    }
    if (type == kCreationBroadcast) {
      ++source.tally.broadcast_creations;
    } else if (type == kCreationMulticast) {
      ++source.tally.multicast_creations;
      if (creation.dst_count == 0)
        ++source.tally.multicasts_without_destinations;
    } else {
      ++source.tally.unicast_creations;
    }
    source.tally.creation_bytes += creation.msg_len;
    if (creation.pe_field != log.pe)
      ++source.tally.foreign_pe_field;
    source.creations.push_back(creation);
  }
}

// The receiver rules of the reconstruction contract, section 4, applied to
// one source PE. A receiver of a creation is a BEGIN_PROCESSING carrying its
// (source PE, event) and its entry method; on the source PE itself one that
// started before the creation is not a candidate. Several candidates on one
// destination are one delivery only when they are executions of the thread
// entry method on one instance, and then the earliest is the receiver; any
// other repetition leaves the destination without receiver fields.
void derive_rows(Source &source, bool clock_reference, int32_t thread_ep) {
  auto &receivers = source.receivers;
  std::sort(receivers.begin(), receivers.end(),
            [](const Receiver &a, const Receiver &b) {
              return std::tie(a.event, a.ep, a.dst, a.start, a.has_recv,
                              a.recv) < std::tie(b.event, b.ep, b.dst, b.start,
                                                 b.has_recv, b.recv);
            });

  struct Destination {
    const Receiver *earliest;
    bool ambiguous;
    bool tie;
  };
  std::vector<Destination> found;
  auto &tally = source.tally;
  source.expected.reserve(source.creations.size());

  for (const Creation &creation : source.creations) {
    Row base;
    base.event = creation.event;
    base.ep = creation.ep;
    base.msg_idx = creation.msg_idx;
    base.msg_len = creation.msg_len;
    base.send = creation.send;
    base.send_to_enqueue = creation.send_to_enqueue;
    base.enqueue = creation.send + creation.send_to_enqueue;
    base.nulls = kNullFanout | kNullDst | kNullRecv | kNullExec |
                 kNullEnqueueToExec | kNullEndToEnd;
    if (creation.kind == kCreationBroadcast) {
      base.is_broadcast = 1;
      base.fanout = creation.fanout;
      base.nulls &= static_cast<uint8_t>(~kNullFanout);
      source.expected.push_back(base);
      ++tally.broadcast_rows;
      continue;
    }

    found.clear();
    const auto key = std::make_pair(creation.event, creation.ep);
    auto candidate = std::lower_bound(
        receivers.begin(), receivers.end(), key,
        [](const Receiver &r, const std::pair<int32_t, int32_t> &k) {
          return std::make_pair(r.event, r.ep) < k;
        });
    for (; candidate != receivers.end() && candidate->event == creation.event &&
           candidate->ep == creation.ep;
         ++candidate) {
      if (candidate->dst == source.pe && candidate->start < creation.send) {
        ++tally.same_pe_before_creation;
        continue;
      }
      if (found.empty() || found.back().earliest->dst != candidate->dst) {
        found.push_back({&*candidate, false, false});
        continue;
      }
      Destination &destination = found.back();
      if (creation.ep == thread_ep &&
          candidate->instance == destination.earliest->instance) {
        ++tally.folded_thread_resumes;
      } else {
        destination.ambiguous = true;
      }
      if (candidate->start == destination.earliest->start &&
          (candidate->has_recv != destination.earliest->has_recv ||
           candidate->recv != destination.earliest->recv))
        destination.tie = true;
    }

    auto emit = [&](int32_t dst, const Destination *destination) {
      Row row = base;
      row.dst = dst;
      row.nulls &= static_cast<uint8_t>(~kNullDst);
      if (destination == nullptr || destination->ambiguous) {
        source.expected.push_back(row);
        return;
      }
      const Receiver &receiver = *destination->earliest;
      row.exec = receiver.start;
      row.nulls &= static_cast<uint8_t>(~kNullExec);
      if (receiver.has_recv != 0) {
        row.recv = receiver.recv;
        row.nulls &= static_cast<uint8_t>(~kNullRecv);
      }
      // Two clocks are compared only when a reference relates them or they
      // are the same clock.
      if (clock_reference || dst == source.pe) {
        row.enqueue_to_exec = receiver.start - row.enqueue;
        row.end_to_end = receiver.start - row.send;
        row.nulls &= static_cast<uint8_t>(~(kNullEnqueueToExec | kNullEndToEnd));
      }
      source.expected.push_back(row);
      ++tally.resolved;
      if (destination->tie)
        ++tally.earliest_ties;
    };

    if (creation.dst_count > 0) {
      const int32_t *listed = source.destinations.data() + creation.dst_begin;
      const int32_t *listed_end = listed + creation.dst_count;
      for (const int32_t *dst = listed; dst != listed_end; ++dst) {
        const auto match = std::find_if(
            found.begin(), found.end(), [&](const Destination &destination) {
              return destination.earliest->dst == *dst;
            });
        if (match == found.end()) {
          ++tally.unmatched_multicast_destinations;
          emit(*dst, nullptr);
        } else {
          if (match->ambiguous)
            ++tally.ambiguous;
          emit(*dst, &*match);
        }
      }
      for (const Destination &destination : found) {
        if (std::find(listed, listed_end, destination.earliest->dst) ==
            listed_end)
          ++tally.receivers_outside_multicast;
      }
      continue;
    }

    if (found.empty()) {
      source.expected.push_back(base);
      ++tally.unmatched_unicasts;
      continue;
    }
    if (found.size() > 1)
      ++tally.multi_pe_unicasts;
    for (const Destination &destination : found) {
      if (destination.ambiguous)
        ++tally.ambiguous;
      emit(destination.earliest->dst, &destination);
    }
  }
  std::sort(source.expected.begin(), source.expected.end());
}

class JsonWriter {
public:
  void begin_object() { open('{'); }
  void end_object() { close('}'); }
  void begin_array() { open('['); }
  void end_array() { close(']'); }

  void key(std::string_view name) {
    separate();
    quote(name);
    out_ += ": ";
    after_key_ = true;
  }
  void value(std::string_view text) {
    separate();
    quote(text);
  }
  void value(const char *text) { value(std::string_view(text)); }
  void value(bool flag) {
    separate();
    out_ += flag ? "true" : "false";
  }
  void value(double number) {
    separate();
    std::array<char, 32> text{};
    std::snprintf(text.data(), text.size(), "%.3f", number);
    out_ += text.data();
  }
  template <class Int>
    requires std::is_integral_v<Int> && (!std::is_same_v<Int, bool>)
  void value(Int number) {
    separate();
    out_ += std::to_string(number);
  }
  void null() {
    separate();
    out_ += "null";
  }
  // Inserts text that is already JSON.
  void raw(std::string_view json) {
    separate();
    out_ += json;
  }
  template <class Value> void field(std::string_view name, const Value &v) {
    key(name);
    value(v);
  }

  [[nodiscard]] auto str() const -> const std::string & { return out_; }

private:
  void open(char bracket) {
    separate();
    out_ += bracket;
    first_.push_back(true);
  }
  void close(char bracket) {
    first_.pop_back();
    out_ += bracket;
  }
  void separate() {
    if (after_key_) {
      after_key_ = false;
      return;
    }
    if (first_.empty())
      return;
    if (!first_.back())
      out_ += ", ";
    first_.back() = false;
  }
  void quote(std::string_view text) {
    out_ += '"';
    for (const char c : text) {
      if (c == '"' || c == '\\') {
        out_ += '\\';
        out_ += c;
      } else if (static_cast<unsigned char>(c) < 0x20) {
        std::array<char, 8> escaped{};
        std::snprintf(escaped.data(), escaped.size(), "\\u%04x",
                      static_cast<unsigned>(c));
        out_ += escaped.data();
      } else {
        out_ += c;
      }
    }
    out_ += '"';
  }

  std::string out_;
  std::vector<bool> first_;
  bool after_key_ = false;
};

void write_row(JsonWriter &json, int32_t src_pe, const Row &row) {
  auto nullable = [&](std::string_view name, uint8_t bit, int64_t value) {
    json.key(name);
    if ((row.nulls & bit) != 0) {
      json.null();
    } else {
      json.value(value);
    }
  };
  json.begin_object();
  json.field("src_pe", src_pe);
  json.field("event", row.event);
  json.field("ep_id", row.ep);
  json.field("msg_idx", row.msg_idx);
  json.field("msg_len", row.msg_len);
  json.field("send_time_us", row.send);
  nullable("enqueue_time_us", kNullEnqueue, row.enqueue);
  json.field("is_broadcast", row.is_broadcast != 0);
  nullable("broadcast_fanout", kNullFanout, row.fanout);
  nullable("dst_pe", kNullDst, row.dst);
  nullable("recv_time_us", kNullRecv, row.recv);
  nullable("exec_start_time_us", kNullExec, row.exec);
  nullable("send_to_enqueue_us", kNullSendToEnqueue, row.send_to_enqueue);
  nullable("enqueue_to_exec_us", kNullEnqueueToExec, row.enqueue_to_exec);
  nullable("end_to_end_us", kNullEndToEnd, row.end_to_end);
  json.end_object();
}

// One disagreement with the raw records it concerns: the creations and
// candidate receivers of the row's event, and both sides' rows for it.
auto describe_mismatch(std::string_view kind, const Source &source,
                       const Row &row, const std::vector<Row> &actual)
    -> std::string {
  constexpr std::size_t limit = 12;
  JsonWriter json;
  json.begin_object();
  json.field("kind", kind);
  json.key("row");
  write_row(json, source.pe, row);

  auto rows_of_event = [&](std::string_view name, const std::vector<Row> &all) {
    json.key(name);
    json.begin_array();
    std::size_t written = 0;
    for (const Row &other : all) {
      if (other.event != row.event)
        continue;
      if (written++ == limit)
        break;
      write_row(json, source.pe, other);
    }
    json.end_array();
  };
  rows_of_event("expected_rows_of_event", source.expected);
  rows_of_event("table_rows_of_event", actual);

  json.key("raw_creations_of_event");
  json.begin_array();
  std::size_t written = 0;
  for (const Creation &creation : source.creations) {
    if (creation.event != row.event)
      continue;
    if (written++ == limit)
      break;
    json.begin_object();
    json.field("type", creation.kind);
    json.field("mIdx", creation.msg_idx);
    json.field("eIdx", creation.ep);
    json.field("itime", creation.send);
    json.field("event", creation.event);
    json.field("pe", creation.pe_field);
    json.field("msglen", creation.msg_len);
    json.field("irecvtime", creation.send_to_enqueue);
    if (creation.kind == kCreationBroadcast)
      json.field("numpes", creation.fanout);
    if (creation.kind == kCreationMulticast) {
      json.key("pes");
      json.begin_array();
      for (uint32_t i = 0; i < creation.dst_count; ++i)
        json.value(source.destinations[creation.dst_begin + i]);
      json.end_array();
    }
    json.end_object();
  }
  json.end_array();

  json.key("raw_begin_processing_of_event");
  json.begin_array();
  written = 0;
  for (const Receiver &receiver : source.receivers) {
    if (receiver.event != row.event)
      continue;
    if (written++ == limit)
      break;
    json.begin_object();
    json.field("log_pe", receiver.dst);
    json.field("eIdx", receiver.ep);
    json.field("itime", receiver.start);
    json.key("irecvtime");
    if (receiver.has_recv != 0) {
      json.value(receiver.recv);
    } else {
      json.value(-1);
    }
    json.field("instance_hash", receiver.instance);
    json.end_object();
  }
  json.end_array();
  json.end_object();
  return json.str();
}

const std::array<const char *, 8> kInt64Columns = {
    "message_id",         "send_time_us",       "enqueue_time_us",
    "recv_time_us",       "exec_start_time_us", "send_to_enqueue_us",
    "enqueue_to_exec_us", "end_to_end_us"};
const std::array<const char *, 7> kInt32Columns = {
    "src_pe", "event", "ep_id", "msg_idx", "msg_len", "broadcast_fanout",
    "dst_pe"};

// Typed access to one record batch of message.parquet, by column name.
class Batch {
public:
  explicit Batch(const arrow::RecordBatch &batch) : length_(batch.num_rows()) {
    auto column = [&](const char *name) {
      auto found = batch.GetColumnByName(name);
      if (found == nullptr)
        fail(std::string("message table batch lacks column ") + name);
      return found;
    };
    auto int32 = [&](const char *name) {
      return std::static_pointer_cast<arrow::Int32Array>(column(name));
    };
    auto int64 = [&](const char *name) {
      return std::static_pointer_cast<arrow::Int64Array>(column(name));
    };
    src_pe_ = int32("src_pe");
    event_ = int32("event");
    ep_ = int32("ep_id");
    msg_idx_ = int32("msg_idx");
    msg_len_ = int32("msg_len");
    fanout_ = int32("broadcast_fanout");
    dst_ = int32("dst_pe");
    send_ = int64("send_time_us");
    enqueue_ = int64("enqueue_time_us");
    recv_ = int64("recv_time_us");
    exec_ = int64("exec_start_time_us");
    send_to_enqueue_ = int64("send_to_enqueue_us");
    enqueue_to_exec_ = int64("enqueue_to_exec_us");
    end_to_end_ = int64("end_to_end_us");
    is_broadcast_ = std::static_pointer_cast<arrow::BooleanArray>(
        column("is_broadcast"));
    if (src_pe_->null_count() + event_->null_count() + ep_->null_count() +
            msg_idx_->null_count() + msg_len_->null_count() +
            send_->null_count() + is_broadcast_->null_count() !=
        0)
      fail("message table holds NULL in a column its schema declares "
           "non-nullable");
  }

  [[nodiscard]] auto length() const -> int64_t { return length_; }
  [[nodiscard]] auto src_pe(int64_t i) const -> int32_t {
    return src_pe_->Value(i);
  }

  [[nodiscard]] auto row(int64_t i) const -> Row {
    Row row;
    row.event = event_->Value(i);
    row.ep = ep_->Value(i);
    row.msg_idx = msg_idx_->Value(i);
    row.msg_len = msg_len_->Value(i);
    row.send = send_->Value(i);
    row.is_broadcast = is_broadcast_->Value(i) ? 1 : 0;
    auto take = [&](const auto &array, uint8_t bit, auto &field) {
      if (array->IsNull(i)) {
        row.nulls |= bit;
      } else {
        field = array->Value(i);
      }
    };
    take(enqueue_, kNullEnqueue, row.enqueue);
    take(fanout_, kNullFanout, row.fanout);
    take(dst_, kNullDst, row.dst);
    take(recv_, kNullRecv, row.recv);
    take(exec_, kNullExec, row.exec);
    take(send_to_enqueue_, kNullSendToEnqueue, row.send_to_enqueue);
    take(enqueue_to_exec_, kNullEnqueueToExec, row.enqueue_to_exec);
    take(end_to_end_, kNullEndToEnd, row.end_to_end);
    return row;
  }

private:
  int64_t length_;
  std::shared_ptr<arrow::Int32Array> src_pe_, event_, ep_, msg_idx_, msg_len_,
      fanout_, dst_;
  std::shared_ptr<arrow::Int64Array> send_, enqueue_, recv_, exec_,
      send_to_enqueue_, enqueue_to_exec_, end_to_end_;
  std::shared_ptr<arrow::BooleanArray> is_broadcast_;
};

template <class T> auto unwrap(arrow::Result<T> result, const char *what) -> T {
  if (!result.ok())
    fail(std::string(what) + ": " + result.status().ToString());
  return std::move(result).ValueOrDie();
}

class MessageTable {
public:
  explicit MessageTable(const std::string &path) {
    // Pre-buffering keeps every column chunk it has read until the reader is
    // closed, which on a full scan is the whole file in memory.
    parquet::ArrowReaderProperties properties;
    properties.set_pre_buffer(false);
    parquet::arrow::FileReaderBuilder builder;
    if (!builder.OpenFile(path).ok())
      fail("cannot open message table " + path);
    reader_ = unwrap(builder.properties(properties)->Build(),
                     "cannot read message table");
    reader_->set_batch_size(1 << 16);
    std::shared_ptr<arrow::Schema> schema;
    if (!reader_->GetSchema(&schema).ok())
      fail("cannot read the message table schema");
    auto require = [&](const char *name, arrow::Type::type type) {
      const int index = schema->GetFieldIndex(name);
      if (index < 0 || schema->field(index)->type()->id() != type)
        fail(std::string("message table column ") + name +
             " is missing or has another type than the frozen schema");
      return index;
    };
    for (const char *name : kInt64Columns)
      all_columns_.push_back(require(name, arrow::Type::INT64));
    for (const char *name : kInt32Columns)
      all_columns_.push_back(require(name, arrow::Type::INT32));
    all_columns_.push_back(require("is_broadcast", arrow::Type::BOOL));
    id_columns_ = {schema->GetFieldIndex("message_id"),
                   schema->GetFieldIndex("src_pe")};
  }

  [[nodiscard]] auto rows() const -> int64_t {
    return reader_->parquet_reader()->metadata()->num_rows();
  }

  // The (message_id, src_pe) pairs in file order.
  template <class Visit> void scan_ids(Visit &&visit) const {
    auto batches = open(id_columns_);
    std::shared_ptr<arrow::RecordBatch> batch;
    while (next(*batches, batch)) {
      auto ids = std::static_pointer_cast<arrow::Int64Array>(
          batch->GetColumnByName("message_id"));
      auto sources = std::static_pointer_cast<arrow::Int32Array>(
          batch->GetColumnByName("src_pe"));
      if (ids->null_count() != 0 || sources->null_count() != 0)
        fail("message table holds NULL message_id or src_pe");
      visit(ids->raw_values(), sources->raw_values(), batch->num_rows());
    }
  }

  template <class Visit> void scan_rows(Visit &&visit) const {
    auto batches = open(all_columns_);
    std::shared_ptr<arrow::RecordBatch> batch;
    while (next(*batches, batch))
      visit(Batch(*batch));
  }

  // Sequential access for a table whose rows are grouped by source PE.
  void start_stream() {
    stream_ = open(all_columns_);
    current_.reset();
    position_ = 0;
  }

  // Appends the next `count` rows, all of which must name `src_pe`.
  void read_rows(int64_t count, int32_t src_pe, std::vector<Row> &out) {
    while (count > 0) {
      if (!current_ || position_ == current_->length()) {
        std::shared_ptr<arrow::RecordBatch> batch;
        if (!next(*stream_, batch))
          fail("message table ended before its row count");
        current_ = std::make_unique<Batch>(*batch);
        position_ = 0;
        continue;
      }
      for (; position_ < current_->length() && count > 0; ++position_, --count) {
        if (current_->src_pe(position_) != src_pe)
          fail("message table changed between two reads");
        out.push_back(current_->row(position_));
      }
    }
  }

private:
  [[nodiscard]] auto open(const std::vector<int> &columns) const
      -> std::unique_ptr<arrow::RecordBatchReader> {
    std::vector<int> groups(
        static_cast<std::size_t>(reader_->num_row_groups()));
    for (std::size_t i = 0; i < groups.size(); ++i)
      groups[i] = static_cast<int>(i);
    return unwrap(reader_->GetRecordBatchReader(groups, columns),
                  "cannot read message table");
  }

  static auto next(arrow::RecordBatchReader &batches,
                   std::shared_ptr<arrow::RecordBatch> &batch) -> bool {
    if (!batches.ReadNext(&batch).ok())
      fail("cannot read message table rows");
    return batch != nullptr;
  }

  std::unique_ptr<parquet::arrow::FileReader> reader_;
  std::vector<int> all_columns_;
  std::vector<int> id_columns_;
  std::unique_ptr<arrow::RecordBatchReader> stream_;
  std::unique_ptr<Batch> current_;
  int64_t position_ = 0;
};

struct TableLayout {
  // One entry per maximal run of equal src_pe, in file order; only complete
  // when `grouped`.
  std::vector<std::pair<int32_t, int64_t>> runs;
  std::map<int32_t, int64_t> rows_of_source;
  bool grouped = true;
  bool ids_strictly_increasing = true;
  bool ids_unique = false;
};

auto scan_layout(const MessageTable &table) -> TableLayout {
  TableLayout layout;
  std::unordered_set<int32_t> closed;
  bool any = false;
  int64_t previous_id = 0;
  int64_t low = 0;
  int64_t high = 0;
  int32_t run_source = 0;
  int64_t run_rows = 0;
  int64_t total = 0;
  auto close_run = [&] {
    if (run_rows == 0)
      return;
    layout.rows_of_source[run_source] += run_rows;
    if (layout.grouped) {
      layout.runs.emplace_back(run_source, run_rows);
      closed.insert(run_source);
    }
    run_rows = 0;
  };
  table.scan_ids([&](const int64_t *ids, const int32_t *sources, int64_t n) {
    for (int64_t i = 0; i < n; ++i) {
      if (any && ids[i] <= previous_id)
        layout.ids_strictly_increasing = false;
      low = any ? std::min(low, ids[i]) : ids[i];
      high = any ? std::max(high, ids[i]) : ids[i];
      previous_id = ids[i];
      if (!any || sources[i] != run_source) {
        close_run();
        run_source = sources[i];
        if (layout.grouped && closed.contains(run_source)) {
          layout.grouped = false;
          layout.runs.clear();
          closed.clear();
        }
      }
      any = true;
      ++run_rows;
    }
    total += n;
  });
  close_run();

  layout.ids_unique = layout.ids_strictly_increasing;
  // Without the ordering, uniqueness is decided exactly by a bitmap when the
  // identifiers are dense enough for one; otherwise it stays unproven.
  const uint64_t span = any ? static_cast<uint64_t>(high - low) + 1 : 0;
  if (!layout.ids_unique && span <= 64 * static_cast<uint64_t>(total) + 1024) {
    std::vector<bool> seen(span, false);
    bool duplicate = false;
    table.scan_ids([&](const int64_t *ids, const int32_t *, int64_t n) {
      for (int64_t i = 0; i < n; ++i) {
        const auto slot = static_cast<uint64_t>(ids[i] - low);
        duplicate = duplicate || seen[slot];
        seen[slot] = true;
      }
    });
    layout.ids_unique = !duplicate;
  }
  return layout;
}

struct Unit {
  int32_t pe;
  // Index into the logs and the receiver buckets, or -1 for a source PE the
  // table names but no log belongs to.
  std::ptrdiff_t log;
  int64_t table_rows;
  // Bucket of its table rows when the table had to be partitioned.
  std::size_t row_bucket;
};

auto seconds_since(std::chrono::steady_clock::time_point start) -> double {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
      .count();
}

} // namespace

auto verify_messages(const Options &options) -> Report {
  Report report;
  const TraceFiles files = discover(options.trace_dir);
  const Sts sts = read_sts(files.sts);
  const bool clock_reference = has_clock_reference(files.projrc);
  const unsigned threads = std::max(1U, options.threads);

  report.trace_dir = options.trace_dir.string();
  report.sts_file = files.sts.string();
  report.message_table = options.message_table.string();
  report.clock_reference = clock_reference;
  report.logs = static_cast<int64_t>(files.logs.size());
  report.thread_entry_method = sts.thread_ep;

  std::unordered_map<int32_t, std::size_t> log_of;
  for (std::size_t i = 0; i < files.logs.size(); ++i)
    log_of.emplace(files.logs[i].pe, i);

  BlockFile scratch(options.scratch_dir, options.scratch_limit_bytes);
  BucketStore<Receiver> receivers(scratch, files.logs.size(),
                                  options.scratch_block_records);

  const auto partition_start = std::chrono::steady_clock::now();
  {
    std::vector<PartitionTally> tallies(threads);
    std::vector<std::exception_ptr> errors(threads);
    std::atomic<std::size_t> next_log{0};
    std::mutex progress_mutex;
    auto work = [&](unsigned worker) {
      try {
        for (std::size_t i = next_log++; i < files.logs.size();
             i = next_log++) {
          partition_log(files.logs[i], sts, log_of, receivers,
                        tallies[worker]);
          if (options.progress && (i + 1) % kProgressInterval == 0) {
            const std::lock_guard lock(progress_mutex);
            options.progress("partitioned the receivers of " +
                             std::to_string(i + 1) + " of " +
                             std::to_string(files.logs.size()) + " logs");
          }
        }
      } catch (...) {
        errors[worker] = std::current_exception();
        next_log = files.logs.size();
      }
    };
    std::vector<std::thread> workers;
    for (unsigned worker = 1; worker < threads; ++worker)
      workers.emplace_back(work, worker);
    work(0);
    for (auto &worker : workers)
      worker.join();
    for (const auto &error : errors) {
      if (error)
        std::rethrow_exception(error);
    }
    for (const auto &tally : tallies) {
      report.begin_processing_records += tally.begin_processing;
      report.malformed_begin_processing += tally.malformed;
      report.receivers_naming_pe_without_log += tally.without_source_log;
    }
  }
  receivers.finish();
  report.seconds_partitioning = seconds_since(partition_start);

  const auto compare_start = std::chrono::steady_clock::now();
  MessageTable table(options.message_table.string());
  const TableLayout layout = scan_layout(table);
  report.table_rows = table.rows();
  report.table_grouped_by_source = layout.grouped;
  report.message_ids_strictly_increasing = layout.ids_strictly_increasing;
  report.message_ids_unique = layout.ids_unique;

  // The schema promises no row order. A table grouped by source PE is read in
  // place, one group per source; any other table is first partitioned by
  // source PE into the scratch file.
  std::vector<Unit> units;
  std::unique_ptr<BucketStore<Row>> table_rows;
  if (layout.grouped) {
    for (const auto &[pe, rows] : layout.runs) {
      const auto log = log_of.find(pe);
      units.push_back({pe,
                       log == log_of.end()
                           ? -1
                           : static_cast<std::ptrdiff_t>(log->second),
                       rows, 0});
    }
    for (std::size_t i = 0; i < files.logs.size(); ++i) {
      if (!layout.rows_of_source.contains(files.logs[i].pe))
        units.push_back(
            {files.logs[i].pe, static_cast<std::ptrdiff_t>(i), 0, 0});
    }
    table.start_stream();
  } else {
    std::map<int32_t, Unit> by_pe;
    for (std::size_t i = 0; i < files.logs.size(); ++i)
      by_pe[files.logs[i].pe] = {files.logs[i].pe,
                                 static_cast<std::ptrdiff_t>(i), 0, 0};
    for (const auto &[pe, rows] : layout.rows_of_source) {
      auto [unit, inserted] = by_pe.try_emplace(pe, Unit{pe, -1, 0, 0});
      unit->second.table_rows = rows;
    }
    std::unordered_map<int32_t, std::size_t> bucket_of;
    for (auto &[pe, unit] : by_pe) {
      unit.row_bucket = units.size();
      bucket_of.emplace(pe, unit.row_bucket);
      units.push_back(unit);
    }
    table_rows = std::make_unique<BucketStore<Row>>(
        scratch, units.size(), options.scratch_block_records);
    table.scan_rows([&](const Batch &batch) {
      for (int64_t i = 0; i < batch.length(); ++i)
        table_rows->push(bucket_of.at(batch.src_pe(i)), batch.row(i));
    });
    table_rows->finish();
  }

  auto prepare = [&](const Unit &unit) {
    Source source;
    source.pe = unit.pe;
    source.has_log = unit.log >= 0;
    if (source.has_log) {
      const auto index = static_cast<std::size_t>(unit.log);
      read_creations(files.logs[index], source);
      source.receivers = receivers.take(index);
      derive_rows(source, clock_reference, sts.thread_ep);
    }
    return source;
  };

  std::deque<std::future<Source>> ahead;
  std::size_t launched = 0;
  std::vector<Row> actual;
  int64_t table_rows_read = 0;

  for (std::size_t current = 0; current < units.size(); ++current) {
    while (launched < units.size() && launched < current + threads) {
      ahead.push_back(
          std::async(threads > 1 ? std::launch::async : std::launch::deferred,
                     prepare, std::cref(units[launched])));
      ++launched;
    }
    const Unit &unit = units[current];
    actual.clear();
    if (layout.grouped) {
      actual.reserve(static_cast<std::size_t>(unit.table_rows));
      table.read_rows(unit.table_rows, unit.pe, actual);
    } else {
      actual = table_rows->take(unit.row_bucket);
    }
    table_rows_read += static_cast<int64_t>(actual.size());
    std::sort(actual.begin(), actual.end());

    const Source source = ahead.front().get();
    ahead.pop_front();
    const auto &tally = source.tally;
    report.unicast_creations += tally.unicast_creations;
    report.broadcast_creations += tally.broadcast_creations;
    report.multicast_creations += tally.multicast_creations;
    report.multicasts_without_destinations +=
        tally.multicasts_without_destinations;
    report.creation_bytes += tally.creation_bytes;
    report.malformed_creations += tally.malformed_creations;
    report.creations_with_foreign_pe_field += tally.foreign_pe_field;
    report.resolved_rows += tally.resolved;
    report.ambiguous_destination_rows += tally.ambiguous;
    report.unmatched_multicast_destination_rows +=
        tally.unmatched_multicast_destinations;
    report.unmatched_unicast_rows += tally.unmatched_unicasts;
    report.broadcast_rows += tally.broadcast_rows;
    report.multi_pe_unicasts += tally.multi_pe_unicasts;
    report.folded_thread_resumes += tally.folded_thread_resumes;
    report.receivers_outside_multicast_list +=
        tally.receivers_outside_multicast;
    report.same_pe_candidates_before_creation += tally.same_pe_before_creation;
    report.earliest_ties_with_differing_recv_time += tally.earliest_ties;
    report.expected_rows += static_cast<int64_t>(source.expected.size());
    report.largest_source_pe_rows =
        std::max({report.largest_source_pe_rows,
                  static_cast<int64_t>(source.expected.size()),
                  static_cast<int64_t>(actual.size())});
    if (!source.has_log)
      ++report.source_pes_in_table_without_log;
    ++report.source_pes_compared;

    PeSummary summary;
    summary.pe = unit.pe;
    summary.has_log = source.has_log;
    summary.creations = static_cast<int64_t>(source.creations.size());
    summary.creation_bytes = tally.creation_bytes;
    summary.broadcasts = tally.broadcast_creations;
    summary.expected_rows = static_cast<int64_t>(source.expected.size());
    summary.table_rows = static_cast<int64_t>(actual.size());
    report.per_pe.push_back(summary);

    if (options.progress && (current + 1) % kProgressInterval == 0)
      options.progress("compared " + std::to_string(current + 1) + " of " +
                       std::to_string(units.size()) + " source PEs, " +
                       std::to_string(report.rows_missing_from_table +
                                      report.rows_unexpected_in_table) +
                       " disagreeing rows so far");

    if (source.expected == actual) {
      report.rows_matched += static_cast<int64_t>(actual.size());
      continue;
    }
    auto expected_row = source.expected.begin();
    auto actual_row = actual.begin();
    auto note = [&](std::string_view kind, const Row &row) {
      if (report.examples.size() < options.max_examples)
        report.examples.push_back(
            describe_mismatch(kind, source, row, actual));
    };
    while (expected_row != source.expected.end() ||
           actual_row != actual.end()) {
      if (actual_row == actual.end() ||
          (expected_row != source.expected.end() &&
           *expected_row < *actual_row)) {
        ++report.rows_missing_from_table;
        note("missing_from_table", *expected_row++);
      } else if (expected_row == source.expected.end() ||
                 *actual_row < *expected_row) {
        ++report.rows_unexpected_in_table;
        note("unexpected_in_table", *actual_row++);
      } else {
        ++report.rows_matched;
        ++expected_row;
        ++actual_row;
      }
    }
  }
  report.seconds_comparing = seconds_since(compare_start);
  report.scratch_bytes_written = scratch.bytes();
  std::sort(
      report.per_pe.begin(), report.per_pe.end(),
      [](const PeSummary &a, const PeSummary &b) { return a.pe < b.pe; });

  if (report.rows_missing_from_table > 0)
    report.failures.push_back(
        std::to_string(report.rows_missing_from_table) +
        " rows the raw records require are not in the table");
  if (report.rows_unexpected_in_table > 0)
    report.failures.push_back(
        std::to_string(report.rows_unexpected_in_table) +
        " table rows are not derivable from the raw records");
  if (table_rows_read != report.table_rows)
    report.failures.push_back("the comparison read " +
                              std::to_string(table_rows_read) + " of " +
                              std::to_string(report.table_rows) +
                              " table rows");
  if (!report.message_ids_unique)
    report.failures.push_back("message_id is not shown to be unique");
  report.passed = report.failures.empty();
  return report;
}

auto Report::to_json() const -> std::string {
  JsonWriter json;
  json.begin_object();
  json.field("tool", "charmvz-verify-messages");
  json.field("passed", passed);
  json.key("failures");
  json.begin_array();
  for (const auto &failure : failures)
    json.value(failure);
  json.end_array();

  json.key("inputs");
  json.begin_object();
  json.field("trace_dir", trace_dir);
  json.field("sts_file", sts_file);
  json.field("message_table", message_table);
  json.field("logs", logs);
  json.field("clock_reference", clock_reference);
  json.key("thread_entry_method");
  if (thread_entry_method < 0) {
    json.null();
  } else {
    json.value(thread_entry_method);
  }
  json.end_object();

  json.key("raw_records");
  json.begin_object();
  json.field("creations", unicast_creations + broadcast_creations +
                              multicast_creations);
  json.field("unicast_creations", unicast_creations);
  json.field("broadcast_creations", broadcast_creations);
  json.field("multicast_creations", multicast_creations);
  json.field("multicasts_without_destinations",
             multicasts_without_destinations);
  json.field("creation_bytes", creation_bytes);
  json.field("malformed_creations", malformed_creations);
  json.field("creations_with_foreign_pe_field",
             creations_with_foreign_pe_field);
  json.field("begin_processing_records", begin_processing_records);
  json.field("malformed_begin_processing", malformed_begin_processing);
  json.field("receivers_naming_pe_without_log",
             receivers_naming_pe_without_log);
  json.end_object();

  json.key("expected_rows");
  json.begin_object();
  json.field("total", expected_rows);
  json.field("resolved", resolved_rows);
  json.field("ambiguous_destination", ambiguous_destination_rows);
  json.field("unmatched_multicast_destination",
             unmatched_multicast_destination_rows);
  json.field("unmatched_unicast", unmatched_unicast_rows);
  json.field("broadcast", broadcast_rows);
  json.end_object();

  json.key("observations");
  json.begin_object();
  json.field("multi_pe_unicasts", multi_pe_unicasts);
  json.field("folded_thread_resumes", folded_thread_resumes);
  json.field("receivers_outside_multicast_list",
             receivers_outside_multicast_list);
  json.field("same_pe_candidates_before_creation",
             same_pe_candidates_before_creation);
  json.field("earliest_ties_with_differing_recv_time",
             earliest_ties_with_differing_recv_time);
  json.end_object();

  json.key("table");
  json.begin_object();
  json.field("rows", table_rows);
  json.field("grouped_by_source_pe", table_grouped_by_source);
  json.field("message_ids_strictly_increasing",
             message_ids_strictly_increasing);
  json.field("message_ids_unique", message_ids_unique);
  json.field("source_pes_without_log", source_pes_in_table_without_log);
  json.end_object();

  json.key("comparison");
  json.begin_object();
  json.field("source_pes_compared", source_pes_compared);
  json.field("rows_matched", rows_matched);
  json.field("rows_missing_from_table", rows_missing_from_table);
  json.field("rows_unexpected_in_table", rows_unexpected_in_table);
  json.key("examples");
  json.begin_array();
  for (const auto &example : examples)
    json.raw(example);
  json.end_array();
  json.end_object();

  json.key("resources");
  json.begin_object();
  json.field("largest_source_pe_rows", largest_source_pe_rows);
  json.field("scratch_bytes_written", scratch_bytes_written);
  json.field("seconds_partitioning", seconds_partitioning);
  json.field("seconds_comparing", seconds_comparing);
  json.end_object();

  json.key("per_source_pe");
  json.begin_array();
  for (const auto &pe : per_pe) {
    json.begin_object();
    json.field("pe", pe.pe);
    json.field("has_log", pe.has_log);
    json.field("creations", pe.creations);
    json.field("creation_bytes", pe.creation_bytes);
    json.field("broadcasts", pe.broadcasts);
    json.field("expected_rows", pe.expected_rows);
    json.field("table_rows", pe.table_rows);
    json.end_object();
  }
  json.end_array();
  json.end_object();
  return json.str() + "\n";
}

} // namespace charmvz::verify
