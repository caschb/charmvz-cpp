#include "parquet_writer.h"
#include <arrow/util/thread_pool.h>
#include <spdlog/spdlog.h>

namespace charmvz {

namespace {

// Shared by every writer. Arrow's own CPU pool has one thread per hardware
// thread, and on the 20-process ChaNGa trace that cost 30% more CPU time and
// a slower conversion than four threads (48.4 s against 46.4 s; two threads
// 49.1 s, eight 45.4 s).
constexpr int kColumnThreads = 4;

auto column_pool() -> arrow::internal::Executor * {
  static const std::shared_ptr<arrow::internal::ThreadPool> pool =
      arrow::internal::ThreadPool::Make(kColumnThreads).ValueOrDie();
  return pool.get();
}

} // namespace

ParquetWriter::ParquetWriter(std::shared_ptr<arrow::Schema> schema,
                             const std::string &file_path,
                             parquet::Compression::type compression)
    : schema_(std::move(schema)) {
  auto out_result = arrow::io::FileOutputStream::Open(file_path);
  if (!out_result.ok()) {
    spdlog::error("Failed to open output file {}: {}", file_path,
                  out_result.status().ToString());
    throw std::runtime_error("Could not open file writer");
  }
  out_stream_ = *out_result;

  // store_schema() serialises the Arrow schema into the file, which is the only
  // way schema-level key-value metadata survives the write. Arrow defaults it
  // off, and without it `schema::execution()`'s papi_event_N -> counter-name
  // mapping is silently dropped, leaving papi_delta_0..5 unidentifiable.
  parquet::ArrowWriterProperties::Builder arrow_builder;
  arrow_builder.store_schema();
  if (parallel_columns_)
    arrow_builder.set_use_threads(true)->set_executor(column_pool());
  auto arrow_props = arrow_builder.build();

  // Parquet's own default is Compression::UNCOMPRESSED; see
  // kDefaultCompression. The codec's default level is deliberate: on this data
  // ZSTD level 9 was measured at only 1% smaller than the default for
  // appreciably more CPU.
  auto writer_props =
      parquet::WriterProperties::Builder().compression(compression)->build();

  auto writer_result =
      parquet::arrow::FileWriter::Open(*schema_, arrow::default_memory_pool(),
                                       out_stream_, writer_props, arrow_props);
  if (!writer_result.ok()) {
    spdlog::error("Failed to open parquet writer for {}: {}", file_path,
                  writer_result.status().ToString());
    throw std::runtime_error("Could not create parquet file writer");
  }
  writer_ = std::move(*writer_result);
}

ParquetWriter::~ParquetWriter() { Close(); }

void ParquetWriter::WriteBatch(std::shared_ptr<arrow::RecordBatch> batch) {
  if (closed_)
    return;
  if (!background_ && !encoder_.joinable()) {
    write_now(batch);
    return;
  }
  std::unique_lock lock(mutex_);
  taken_.wait(lock, [this] { return waiting_ == nullptr; });
  waiting_ = std::move(batch);
  if (!encoder_.joinable())
    encoder_ = std::thread([this] { encode_batches(); });
  lock.unlock();
  handed_over_.notify_one();
}

void ParquetWriter::EncodeInBackground(bool enabled) { background_ = enabled; }

void ParquetWriter::encode_batches() {
  while (true) {
    std::unique_lock lock(mutex_);
    handed_over_.wait(lock,
                      [this] { return stopping_ || waiting_ != nullptr; });
    if (waiting_ == nullptr)
      return;
    auto batch = std::move(waiting_);
    waiting_ = nullptr;
    lock.unlock();
    taken_.notify_one();
    write_now(batch);
  }
}

void ParquetWriter::write_now(
    const std::shared_ptr<arrow::RecordBatch> &batch) {
  arrow::Status status;
  if (parallel_columns_) {
    // Arrow encodes columns on its CPU thread pool only for a buffered row
    // group. One is opened per batch so row groups stay what WriteTable makes.
    status = writer_->NewBufferedRowGroup();
    if (status.ok())
      status = writer_->WriteRecordBatch(*batch);
  } else {
    auto table_result = arrow::Table::FromRecordBatches({batch});
    if (!table_result.ok()) {
      spdlog::error("Failed to create table from batch: {}",
                    table_result.status().ToString());
      return;
    }
    status = writer_->WriteTable(**table_result, batch->num_rows());
  }
  if (!status.ok()) {
    spdlog::error("Failed to write batch to parquet: {}", status.ToString());
  }
}

void ParquetWriter::Close() {
  if (closed_)
    return;
  if (encoder_.joinable()) {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    handed_over_.notify_one();
    encoder_.join();
  }
  if (writer_) {
    auto status = writer_->Close();
    if (!status.ok()) {
      spdlog::error("Failed to close parquet writer: {}", status.ToString());
    }
  }
  if (out_stream_) {
    auto status = out_stream_->Close();
    if (!status.ok()) {
      spdlog::error("Failed to close output stream: {}", status.ToString());
    }
  }
  closed_ = true;
}

} // namespace charmvz
