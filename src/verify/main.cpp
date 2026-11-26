#include "CLI/CLI.hpp"
#include "message_verifier.h"
#include "spdlog/spdlog.h"

#include <cctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace {

auto parse_size(const std::string &text) -> uint64_t {
  std::size_t used = 0;
  const uint64_t number = std::stoull(text, &used);
  if (used == text.size())
    return number;
  if (used + 1 != text.size())
    throw std::invalid_argument("unreadable size " + text);
  switch (std::toupper(static_cast<unsigned char>(text[used]))) {
  case 'K':
    return number << 10;
  case 'M':
    return number << 20;
  case 'G':
    return number << 30;
  default:
    throw std::invalid_argument("unreadable size " + text);
  }
}

} // namespace

// Exit status: 0 the table agrees with the logs, 1 it does not, 2 the inputs
// could not be verified.
auto main(int argc, char **argv) -> int {
  charmvz::verify::Options options;
  std::filesystem::path tables;
  std::filesystem::path report_path;
  std::string scratch_limit = "0";

  CLI::App app{"Checks message.parquet against the raw Projections logs: "
               "every row against its creation record, every receiver "
               "against the reconstruction contract"};
  app.add_option("-l,--logs", options.trace_dir, "Trace directory")
      ->required()
      ->check(CLI::ExistingDirectory);
  app.add_option("-t,--tables", tables,
                 "Directory of the converted tables, or message.parquet "
                 "itself")
      ->required()
      ->check(CLI::ExistingPath);
  app.add_option("-r,--report", report_path, "Write the JSON report here");
  app.add_option("--scratch-dir", options.scratch_dir,
                 "Directory for the receiver partition; defaults to the "
                 "system temp directory (TMPDIR)")
      ->check(CLI::ExistingDirectory);
  app.add_option("--scratch-limit", scratch_limit,
                 "Abort if the partition would exceed this size, e.g. 8G; "
                 "0 = unlimited")
      ->capture_default_str();
  app.add_option("-j,--threads", options.threads, "Worker threads")
      ->capture_default_str();
  app.add_option("--max-examples", options.max_examples,
                 "Mismatching rows to describe in the report")
      ->capture_default_str();
  CLI11_PARSE(app, argc, argv);

  try {
    options.scratch_limit_bytes = parse_size(scratch_limit);
    options.message_table = std::filesystem::is_directory(tables)
                                ? tables / "message.parquet"
                                : tables;
    options.progress = [](const std::string &line) { spdlog::info(line); };
    const auto report = charmvz::verify::verify_messages(options);
    const std::string json = report.to_json();
    if (!report_path.empty()) {
      std::ofstream out(report_path);
      out << json;
      if (!out.flush())
        throw std::runtime_error("cannot write " + report_path.string());
    }
    spdlog::info("{} raw creations, {} expected rows, {} table rows: {} "
                 "matched, {} missing, {} unexpected",
                 report.unicast_creations + report.broadcast_creations +
                     report.multicast_creations,
                 report.expected_rows, report.table_rows, report.rows_matched,
                 report.rows_missing_from_table,
                 report.rows_unexpected_in_table);
    spdlog::info("{} resolved, {} ambiguous destinations, {} multicast "
                 "destinations and {} unicasts without receiver, {} "
                 "broadcasts",
                 report.resolved_rows, report.ambiguous_destination_rows,
                 report.unmatched_multicast_destination_rows,
                 report.unmatched_unicast_rows, report.broadcast_rows);
    for (const auto &failure : report.failures)
      spdlog::error("{}", failure);
    if (report.passed) {
      spdlog::info("message.parquet agrees with the raw logs");
      return 0;
    }
    if (report_path.empty())
      std::fputs(json.c_str(), stdout);
    return 1;
  } catch (const std::exception &e) {
    spdlog::error("Verification aborted: {}", e.what());
    return 2;
  }
}
