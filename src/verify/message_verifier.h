#pragma once

// Independent check of message.parquet against the raw Projections logs.
//
// Nothing here includes or links the converter: the record reading, the
// receiver rules of notes/reconstruction-contract.md (section 4) and the
// partitioning are implemented a second time, so that a defect in the
// converter's parser, sorters or merge join cannot hide itself.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace charmvz::verify {

struct Options {
  // Directory holding the `.sts`, the optional `.projrc` and the per-PE logs.
  std::filesystem::path trace_dir;
  std::filesystem::path message_table;
  // Where the receiver partition is written; empty means the system temp
  // directory. The file is unlinked as soon as it is created.
  std::filesystem::path scratch_dir;
  // 0 = unlimited. Exceeding it aborts the verification.
  uint64_t scratch_limit_bytes = 0;
  unsigned threads = 1;
  std::size_t max_examples = 10;
  // Test hook: records per scratch block; 0 derives it from the bucket count.
  std::size_t scratch_block_records = 0;
  // Called with a line of progress now and then; may be empty.
  std::function<void(const std::string &)> progress;
};

struct PeSummary {
  int32_t pe = 0;
  bool has_log = false;
  int64_t creations = 0;
  int64_t creation_bytes = 0;
  int64_t broadcasts = 0;
  int64_t expected_rows = 0;
  int64_t table_rows = 0;
};

struct Report {
  bool passed = false;
  // Reasons the verification failed, in plain words; empty when it passed.
  std::vector<std::string> failures;

  std::string trace_dir;
  std::string sts_file;
  std::string message_table;
  bool clock_reference = false;
  int64_t logs = 0;
  int32_t thread_entry_method = -1;

  // Raw records.
  int64_t unicast_creations = 0;
  int64_t broadcast_creations = 0;
  int64_t multicast_creations = 0;
  int64_t multicasts_without_destinations = 0;
  int64_t creation_bytes = 0;
  int64_t malformed_creations = 0;
  int64_t creations_with_foreign_pe_field = 0;
  int64_t begin_processing_records = 0;
  int64_t malformed_begin_processing = 0;
  int64_t receivers_naming_pe_without_log = 0;

  // Rows the contract requires, by kind. They sum to `expected_rows`.
  int64_t expected_rows = 0;
  int64_t resolved_rows = 0;
  int64_t ambiguous_destination_rows = 0;
  int64_t unmatched_multicast_destination_rows = 0;
  int64_t unmatched_unicast_rows = 0;
  int64_t broadcast_rows = 0;

  // Observations made while deriving them.
  int64_t multi_pe_unicasts = 0;
  int64_t folded_thread_resumes = 0;
  int64_t receivers_outside_multicast_list = 0;
  int64_t same_pe_candidates_before_creation = 0;
  // Resolved destinations whose earliest candidates tie on start time but
  // differ in receive time; the expected row then takes the smaller one.
  int64_t earliest_ties_with_differing_recv_time = 0;

  // The table.
  int64_t table_rows = 0;
  bool table_grouped_by_source = false;
  bool message_ids_strictly_increasing = false;
  bool message_ids_unique = false;
  int64_t source_pes_in_table_without_log = 0;

  // The comparison.
  int64_t source_pes_compared = 0;
  int64_t rows_matched = 0;
  int64_t rows_missing_from_table = 0;
  int64_t rows_unexpected_in_table = 0;
  // Each example is one JSON object, already serialised.
  std::vector<std::string> examples;

  int64_t largest_source_pe_rows = 0;
  uint64_t scratch_bytes_written = 0;
  double seconds_partitioning = 0;
  double seconds_comparing = 0;

  std::vector<PeSummary> per_pe;

  [[nodiscard]] auto to_json() const -> std::string;
};

// Throws std::runtime_error when the inputs cannot be verified at all (no STS,
// a table with another schema, a log the converter itself would have refused,
// scratch exhausted). A table that disagrees with the logs is not an error: it
// returns a Report with `passed == false`.
auto verify_messages(const Options &options) -> Report;

} // namespace charmvz::verify
