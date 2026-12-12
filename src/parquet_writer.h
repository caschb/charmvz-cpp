#pragma once
#include <arrow/api.h>
#include <arrow/io/file.h>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <parquet/arrow/writer.h>
#include <string>
#include <thread>

namespace charmvz {

// Parquet writes nothing compressed by default, which on trace data is a large
// and needless cost: the tables are wide runs of small integers and timestamps
// that compress heavily. ZSTD is chosen over Snappy for the better ratio at
// negligible extra write time; both are compiled into Arrow and readable by
// pyarrow/polars without extra configuration.
inline constexpr auto kDefaultCompression = parquet::Compression::ZSTD;

class ParquetWriter {
public:
  ParquetWriter(std::shared_ptr<arrow::Schema> schema,
                const std::string &file_path,
                parquet::Compression::type compression = kDefaultCompression);
  ~ParquetWriter();

  // Hands the batch to this writer's encoding thread and returns. Encoding
  // and compressing are about a quarter of a conversion's CPU time and need
  // nothing from the caller. At most one batch waits while another is being
  // encoded, so a writer holds up to two row groups beyond its builder's.
  // Batches are written in the order they were handed over.
  void WriteBatch(std::shared_ptr<arrow::RecordBatch> batch);
  // With `enabled` false every writer encodes inside WriteBatch instead. A
  // conversion under a memory budget does that: the budget's floor counts one
  // row group per table, not the two more a writer's thread can hold.
  static void EncodeInBackground(bool enabled);
  // Waits for every batch handed over to be written, then closes the file.
  void Close();

private:
  void encode_batches();
  void write_now(const std::shared_ptr<arrow::RecordBatch> &batch);

  std::shared_ptr<arrow::Schema> schema_;
  std::shared_ptr<arrow::io::FileOutputStream> out_stream_;
  std::unique_ptr<parquet::arrow::FileWriter> writer_;
  bool closed_ = false;

  static inline std::atomic<bool> background_{true};
  // A buffered row group keeps its encoded columns in memory until it is
  // complete, so a conversion under a memory budget keeps the serial path.
  const bool parallel_columns_ = background_;
  std::mutex mutex_;
  std::condition_variable handed_over_;
  std::condition_variable taken_;
  std::shared_ptr<arrow::RecordBatch> waiting_;
  bool stopping_ = false;
  // Started by the first batch: most writers of a run see few or none.
  std::thread encoder_;
};

} // namespace charmvz
