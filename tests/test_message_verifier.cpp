// The message verifier, driven the way it is used: the converter writes
// message.parquet from a trace, and the verifier re-derives every row from the
// raw logs. A verifier is only worth having if it also rejects tables that are
// wrong, so most cases here edit a correct table and require the edit to be
// found.

#include "log_parser.h"
#include "message_verifier.h"
#include "metadata_tables.h"
#include "rc_parser.h"
#include "reconstruction.h"
#include "schema.h"
#include "sts_parser.h"
#include "trace_fixture.h"

#include <catch2/catch_test_macros.hpp>

#include <arrow/builder.h>
#include <arrow/io/file.h>
#include <parquet/arrow/writer.h>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using charmvz::test::ParquetTable;
using charmvz::test::TempTrace;
using charmvz::verify::Options;
using charmvz::verify::Report;

constexpr auto kSts = "PROJECTIONS_ID \n"
                      "VERSION 11.0\n"
                      "PROCESSORS 3\n"
                      "TOTAL_CHARES 2\n"
                      "CHARE 0 \"AGroup\" -1\n"
                      "CHARE 1 \"Array1D\" 1\n"
                      "ENTRY CHARE 0 \"dummy_thread_ep\" 1 0\n"
                      "ENTRY CHARE 10 \"gmethod()\" 0 0\n"
                      "ENTRY CHARE 11 \"one(dummyMsg*)\" 1 0\n"
                      "ENTRY CHARE 12 \"two(dummyMsg*)\" 1 0\n"
                      "MESSAGE 0 64\n"
                      "TOTAL_EVENTS 0\n"
                      "TOTAL_STATS 0\n"
                      "END\n";

void convert(const TempTrace &trace) {
  const auto sts = charmvz::parse_sts_file(trace.sts_path());
  const auto rc = charmvz::parse_rc_file(trace.rc_path());
  charmvz::write_metadata_tables(sts, trace.out_dir());
  auto result = charmvz::process_logs(trace.log_paths(), sts, rc,
                                      trace.out_dir(), charmvz::NO_STEP_EVENT);
  charmvz::reconstruct_message_and_migration(result, rc, trace.out_dir());
}

auto s(int64_t v) -> std::string { return std::to_string(v); }

// type mIdx eIdx itime event pe msglen irecvtime [numpes [pes]]
auto creation(int event, int64_t itime, int src_pe, int ep = 11)
    -> std::string {
  return "1 0 " + s(ep) + " " + s(itime) + " " + s(event) + " " + s(src_pe) +
         " 64 3\n";
}
// type mIdx eIdx itime event pe msglen irecvtime idx icputime, then its END.
auto execution(int event, int64_t itime, int src_pe, int index, int ep = 11,
               const std::string &recv = "0") -> std::string {
  return "2 0 " + s(ep) + " " + s(itime) + " " + s(event) + " " + s(src_pe) +
         " 64 " + recv + " " + s(index) + " 0\n3 0 " + s(ep) + " " +
         s(itime + 20) + " " + s(event) + " " + s(src_pe) + " 0 0\n";
}

// Three PEs exchanging every kind of message the receiver rules distinguish:
// unicasts (some to the sender itself, some never received, some with an
// unavailable receive time), multicasts with a receiver outside their list,
// broadcasts, thread resumes, thread-entry executions on different elements,
// repeated receivers that are not resumes, a
// receiver of another entry method under the creation's pair, a same-PE
// execution that precedes its creation, a unicast processed on two PEs and a
// receiver nobody sent to.
void add_mixed_logs(TempTrace &trace) {
  std::vector<std::string> logs(3);
  for (int src = 0; src < 3; ++src) {
    for (int i = 0; i < 80; ++i) {
      const int64_t t = 10000 + (1000 * i) + (100 * src);
      const int dst = (src + i) % 3;
      const int element = (i + src) % 6;
      if (i % 15 == 0) {
        logs[src] += "20 0 10 " + s(t) + " " + s(i) + " " + s(src) + " 64 2 3\n";
      } else if (i % 10 == 0) {
        logs[src] +=
            "21 0 11 " + s(t) + " " + s(i) + " " + s(src) + " 64 2 2 0 2\n";
        for (const int d : {1, 2})
          logs[d] += execution(i, t + 50 + d, src, element);
      } else if (i % 13 == 6) {
        logs[src] += creation(i, t, src, 0);
        for (const int resume : {300, 200})
          logs[dst] += execution(i, t + resume, src, element, 0);
      } else if (i % 23 == 8) {
        // Thread-entry executions on two elements are not one thread.
        logs[src] += creation(i, t, src, 0);
        logs[dst] += execution(i, t + 200, src, element, 0) +
                     execution(i, t + 300, src, element + 1, 0);
      } else if (i % 17 == 5) {
        logs[src] += creation(i, t, src);
        logs[(src + 1) % 3] += execution(i, t + 60, src, element);
        logs[(src + 2) % 3] += execution(i, t + 70, src, element);
      } else if (i % 19 == 7) {
        // The sender ran this serial before creating it; only the later
        // execution can have processed the message.
        logs[src] += execution(i, t - 500, src, element) + creation(i, t, src) +
                     execution(i, t + 40, src, element);
      } else {
        logs[src] += creation(i, t, src);
        if (i % 7 == 3)
          continue;
        logs[dst] += execution(i, t + 60, src, element, 11,
                               i % 4 == 0 ? "18446744073709551615" : "0");
        if (i % 11 == 4)
          logs[dst] += execution(i, t + 95, src, element);
        if (i % 9 == 2)
          logs[dst] += execution(i, t + 30, src, element, 12);
      }
    }
    logs[(src + 1) % 3] += execution(900 + src, 96000, src, 2);
  }
  for (int pe = 0; pe < 3; ++pe)
    trace.add_log(pe, logs[pe]);
}

auto verify(const TempTrace &trace, const std::string &table = {},
            unsigned threads = 1) -> Report {
  Options options;
  options.trace_dir = std::filesystem::path(trace.sts_path()).parent_path();
  options.message_table =
      table.empty() ? trace.out_dir() + "/message.parquet" : table;
  options.threads = threads;
  // Small blocks, so that every bucket spans several of them.
  options.scratch_block_records = 7;
  return charmvz::verify::verify_messages(options);
}

// message.parquet as editable columns.
struct Messages {
  std::map<std::string, std::vector<std::optional<int64_t>>> ints;
  std::vector<std::optional<bool>> is_broadcast;

  [[nodiscard]] auto rows() const -> std::size_t { return is_broadcast.size(); }

  // First row satisfying `wanted`; the fixture guarantees one exists.
  [[nodiscard]] auto
  find(const std::function<bool(std::size_t)> &wanted) const -> std::size_t {
    for (std::size_t i = 0; i < rows(); ++i) {
      if (wanted(i))
        return i;
    }
    FAIL("the fixture holds no such row");
    return 0;
  }
};

auto load(const std::string &path) -> Messages {
  ParquetTable table(path);
  Messages messages;
  const auto schema = charmvz::schema::message();
  for (const auto &field : schema->fields()) {
    if (field->name() == "is_broadcast") {
      messages.is_broadcast = table.bools(field->name());
    } else {
      messages.ints[field->name()] = table.ints(field->name());
    }
  }
  return messages;
}

// Writes the rows in the order `order` lists them.
void store(const Messages &messages, const std::string &path,
           const std::vector<std::size_t> &order) {
  const auto schema = charmvz::schema::message();
  std::vector<std::shared_ptr<arrow::Array>> columns;
  for (const auto &field : schema->fields()) {
    std::shared_ptr<arrow::Array> column;
    if (field->type()->id() == arrow::Type::BOOL) {
      arrow::BooleanBuilder builder;
      for (const std::size_t row : order)
        REQUIRE(builder.Append(*messages.is_broadcast[row]).ok());
      REQUIRE(builder.Finish(&column).ok());
    } else {
      const auto &values = messages.ints.at(field->name());
      auto append = [&](auto &builder) {
        for (const std::size_t row : order) {
          if (values[row]) {
            REQUIRE(builder.Append(static_cast<decltype(builder.GetValue(0))>(
                               *values[row]))
                        .ok());
          } else {
            REQUIRE(builder.AppendNull().ok());
          }
        }
        REQUIRE(builder.Finish(&column).ok());
      };
      if (field->type()->id() == arrow::Type::INT32) {
        arrow::Int32Builder builder;
        append(builder);
      } else {
        arrow::Int64Builder builder;
        append(builder);
      }
    }
    columns.push_back(column);
  }
  auto sink = arrow::io::FileOutputStream::Open(path).ValueOrDie();
  // Several row groups, so a reader has to cross their boundaries.
  REQUIRE(parquet::arrow::WriteTable(*arrow::Table::Make(schema, columns),
                                     arrow::default_memory_pool(), sink, 50)
              .ok());
}

void store(const Messages &messages, const std::string &path) {
  std::vector<std::size_t> order(messages.rows());
  for (std::size_t i = 0; i < order.size(); ++i)
    order[i] = i;
  store(messages, path, order);
}

struct MixedTrace {
  explicit MixedTrace(bool with_projrc = true) : trace(kSts) {
    if (with_projrc)
      trace.add_projrc(0, 0);
    add_mixed_logs(trace);
    convert(trace);
    table = trace.out_dir() + "/message.parquet";
    edited = trace.out_dir() + "/edited.parquet";
  }
  TempTrace trace;
  std::string table;
  std::string edited;
};

} // namespace

TEST_CASE("The converter's messages agree with the raw logs",
          "[verify][message]") {
  SECTION("with a clock reference") {
    MixedTrace mixed;
    const Report report = verify(mixed.trace);
    INFO(report.to_json());
    CHECK(report.passed);
    CHECK(report.rows_matched == report.table_rows);
    CHECK(report.table_rows == report.expected_rows);
    CHECK(report.table_grouped_by_source);
    CHECK(report.message_ids_unique);
    // Every branch of the receiver rules is exercised by the fixture.
    CHECK(report.resolved_rows > 0);
    CHECK(report.ambiguous_destination_rows > 0);
    CHECK(report.unmatched_multicast_destination_rows > 0);
    CHECK(report.unmatched_unicast_rows > 0);
    CHECK(report.broadcast_rows > 0);
    CHECK(report.multi_pe_unicasts > 0);
    CHECK(report.folded_thread_resumes > 0);
    CHECK(report.receivers_outside_multicast_list > 0);
    CHECK(report.same_pe_candidates_before_creation > 0);
    CHECK(report.resolved_rows + report.ambiguous_destination_rows +
              report.unmatched_multicast_destination_rows +
              report.unmatched_unicast_rows + report.broadcast_rows ==
          report.expected_rows);
  }
  SECTION("without one, and on two threads") {
    MixedTrace mixed(false);
    const Report report = verify(mixed.trace, {}, 2);
    INFO(report.to_json());
    CHECK(report.passed);
    CHECK_FALSE(report.clock_reference);
    CHECK(report.rows_matched == report.table_rows);
  }
}

TEST_CASE("Row order is not part of the schema", "[verify][message]") {
  // Interleaving the sources defeats the grouped read, so the rows go through
  // the scratch partition instead.
  MixedTrace mixed;
  const Messages messages = load(mixed.table);
  std::vector<std::size_t> order(messages.rows());
  for (std::size_t i = 0; i < order.size(); ++i)
    order[i] = (i * 7) % order.size();
  REQUIRE(std::set<std::size_t>(order.begin(), order.end()).size() ==
          order.size());
  store(messages, mixed.edited, order);

  const Report report = verify(mixed.trace, mixed.edited);
  INFO(report.to_json());
  CHECK_FALSE(report.table_grouped_by_source);
  CHECK_FALSE(report.message_ids_strictly_increasing);
  CHECK(report.message_ids_unique);
  CHECK(report.passed);
  CHECK(report.rows_matched == report.table_rows);
}

TEST_CASE("A table that departs from the logs is rejected",
          "[verify][message]") {
  MixedTrace mixed;
  Messages messages = load(mixed.table);
  auto &exec = messages.ints.at("exec_start_time_us");
  auto &dst = messages.ints.at("dst_pe");
  const auto &src = messages.ints.at("src_pe");
  const auto &event = messages.ints.at("event");
  const auto &ep = messages.ints.at("ep_id");
  const auto resolved = [&](std::size_t i) { return exec[i].has_value(); };

  SECTION("a creation field differs") {
    const std::size_t row = messages.find(resolved);
    messages.ints.at("msg_len")[row] = 65;
    store(messages, mixed.edited);
    const Report report = verify(mixed.trace, mixed.edited);
    CHECK_FALSE(report.passed);
    CHECK(report.rows_missing_from_table == 1);
    CHECK(report.rows_unexpected_in_table == 1);
    CHECK(report.rows_matched == report.table_rows - 1);
    REQUIRE(report.examples.size() == 2);
    CHECK(report.examples[0].find("raw_creations_of_event") !=
          std::string::npos);
  }

  SECTION("a row is absent") {
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < messages.rows(); ++i) {
      if (i != messages.rows() / 2)
        order.push_back(i);
    }
    store(messages, mixed.edited, order);
    const Report report = verify(mixed.trace, mixed.edited);
    CHECK_FALSE(report.passed);
    CHECK(report.rows_missing_from_table == 1);
    CHECK(report.rows_unexpected_in_table == 0);
  }

  SECTION("a row is duplicated under a fresh identifier") {
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < messages.rows(); ++i)
      order.push_back(i);
    messages.ints.at("message_id")
        .push_back(static_cast<int64_t>(messages.rows()) + 1);
    for (auto &[name, values] : messages.ints) {
      if (name != "message_id")
        values.push_back(values[3]);
    }
    messages.is_broadcast.push_back(messages.is_broadcast[3]);
    order.push_back(order.size());
    store(messages, mixed.edited, order);
    const Report report = verify(mixed.trace, mixed.edited);
    CHECK_FALSE(report.passed);
    CHECK(report.rows_unexpected_in_table == 1);
    CHECK(report.rows_missing_from_table == 0);
  }

  SECTION("an identifier repeats") {
    messages.ints.at("message_id")[5] = messages.ints.at("message_id")[4];
    store(messages, mixed.edited);
    const Report report = verify(mixed.trace, mixed.edited);
    CHECK_FALSE(report.passed);
    CHECK_FALSE(report.message_ids_unique);
    CHECK(report.rows_matched == report.table_rows);
  }

  SECTION("the receiver is an execution of another entry method") {
    // Event i with i % 9 == 2 has an execution of entry method 12 on the
    // destination, 30 us before the eligible one. It exists in the log and
    // carries the creation's pair, so a check for existence alone accepts it.
    const std::size_t row = messages.find([&](std::size_t i) {
      return resolved(i) && ep[i] == 11 && *event[i] % 9 == 2 &&
             *event[i] % 17 != 5 && *event[i] % 19 != 7 && *event[i] % 10 != 0;
    });
    exec[row] = *exec[row] - 30;
    messages.ints.at("enqueue_to_exec_us")[row] =
        *messages.ints.at("enqueue_to_exec_us")[row] - 30;
    messages.ints.at("end_to_end_us")[row] =
        *messages.ints.at("end_to_end_us")[row] - 30;
    store(messages, mixed.edited);
    const Report report = verify(mixed.trace, mixed.edited);
    CHECK_FALSE(report.passed);
    CHECK(report.rows_unexpected_in_table == 1);
    CHECK(report.rows_missing_from_table == 1);
  }

  SECTION("the receiver ran on the sender before the creation existed") {
    const std::size_t row = messages.find([&](std::size_t i) {
      return resolved(i) && *event[i] % 19 == 7 && src[i] == dst[i];
    });
    exec[row] = *exec[row] - 540;
    messages.ints.at("enqueue_to_exec_us")[row] =
        *messages.ints.at("enqueue_to_exec_us")[row] - 540;
    messages.ints.at("end_to_end_us")[row] =
        *messages.ints.at("end_to_end_us")[row] - 540;
    store(messages, mixed.edited);
    const Report report = verify(mixed.trace, mixed.edited);
    CHECK_FALSE(report.passed);
    CHECK(report.rows_unexpected_in_table == 1);
  }

  SECTION("an ambiguous destination is given one of its receivers") {
    const std::size_t row = messages.find([&](std::size_t i) {
      return !resolved(i) && dst[i].has_value() && ep[i] == 11 &&
             *event[i] % 11 == 4 && *event[i] % 10 != 0;
    });
    const int64_t send = *messages.ints.at("send_time_us")[row];
    exec[row] = send + 60;
    messages.ints.at("recv_time_us")[row] = 0;
    messages.ints.at("enqueue_to_exec_us")[row] = 57;
    messages.ints.at("end_to_end_us")[row] = 60;
    store(messages, mixed.edited);
    const Report report = verify(mixed.trace, mixed.edited);
    CHECK_FALSE(report.passed);
    CHECK(report.rows_unexpected_in_table == 1);
    CHECK(report.rows_missing_from_table == 1);
  }

  SECTION("a thread resume other than the earliest is the receiver") {
    const std::size_t row = messages.find(
        [&](std::size_t i) { return resolved(i) && ep[i] == 0; });
    exec[row] = *exec[row] + 100;
    messages.ints.at("enqueue_to_exec_us")[row] =
        *messages.ints.at("enqueue_to_exec_us")[row] + 100;
    messages.ints.at("end_to_end_us")[row] =
        *messages.ints.at("end_to_end_us")[row] + 100;
    store(messages, mixed.edited);
    const Report report = verify(mixed.trace, mixed.edited);
    CHECK_FALSE(report.passed);
    CHECK(report.rows_unexpected_in_table == 1);
  }

  SECTION("a message is attributed to another destination") {
    const std::size_t row = messages.find([&](std::size_t i) {
      return resolved(i) && src[i] != dst[i];
    });
    dst[row] = *src[row];
    store(messages, mixed.edited);
    const Report report = verify(mixed.trace, mixed.edited);
    CHECK_FALSE(report.passed);
    CHECK(report.rows_unexpected_in_table == 1);
  }

  SECTION("a source PE has no log") {
    for (auto &value : messages.ints.at("src_pe")) {
      if (value == 2)
        value = 7;
    }
    store(messages, mixed.edited);
    const Report report = verify(mixed.trace, mixed.edited);
    CHECK_FALSE(report.passed);
    CHECK(report.source_pes_in_table_without_log == 1);
    CHECK(report.rows_unexpected_in_table == report.rows_missing_from_table);
    CHECK(report.rows_unexpected_in_table > 0);
  }
}

TEST_CASE("Cross-PE differences without a clock reference are rejected",
          "[verify][message]") {
  MixedTrace mixed(false);
  Messages messages = load(mixed.table);
  const auto &exec = messages.ints.at("exec_start_time_us");
  const auto &src = messages.ints.at("src_pe");
  const auto &dst = messages.ints.at("dst_pe");
  const std::size_t row = messages.find([&](std::size_t i) {
    return exec[i].has_value() && src[i] != dst[i];
  });
  REQUIRE_FALSE(messages.ints.at("end_to_end_us")[row].has_value());
  messages.ints.at("end_to_end_us")[row] =
      *exec[row] - *messages.ints.at("send_time_us")[row];
  store(messages, mixed.edited);
  const Report report = verify(mixed.trace, mixed.edited);
  CHECK_FALSE(report.passed);
  CHECK(report.rows_unexpected_in_table == 1);
}
