// Standalone check of src/include/grib2_idx.hpp, src/include/grib2_message.hpp and src/include/grib2_parallel.hpp.
//
// Build and run from the repository root:
//   g++ -std=c++17 -O2 -pthread -I src/include test/cpp/idx_check.cpp -o /tmp/idx_check && /tmp/idx_check
//
// Reference data comes from test/data/generate_message_reference.py (an independent regex implementation of the
// .idx format, and ecCodes for the message sections).

#include "grib2_idx.hpp"
#include "grib2_message.hpp"
#include "grib2_parallel.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace duckdb;

static int failures = 0;
static int checks = 0;

static void Check(bool ok, const std::string &what) {
	checks++;
	if (!ok) {
		failures++;
		if (failures <= 25) {
			std::cerr << "FAIL: " << what << "\n";
		}
	}
}

static std::string ReadFile(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	if (!in) {
		std::cerr << "cannot open " << path << " (run from the repository root)\n";
		std::exit(2);
	}
	std::ostringstream buffer;
	buffer << in.rdbuf();
	return buffer.str();
}

static std::vector<std::string> SplitTabs(const std::string &line) {
	std::vector<std::string> fields;
	size_t start = 0;
	while (true) {
		const size_t tab = line.find('\t', start);
		if (tab == std::string::npos) {
			fields.push_back(line.substr(start));
			return fields;
		}
		fields.push_back(line.substr(start, tab - start));
		start = tab + 1;
	}
}

static std::vector<std::vector<std::string>> ReadTsv(const std::string &path) {
	std::vector<std::vector<std::string>> rows;
	std::istringstream in(ReadFile(path));
	std::string line;
	while (std::getline(in, line)) {
		if (!line.empty() && line[0] != '#') {
			rows.push_back(SplitTabs(line));
		}
	}
	return rows;
}

static bool SameOptionalDouble(const std::optional<double> &actual, const std::string &expected) {
	if (expected == "NA") {
		return !actual.has_value();
	}
	return actual.has_value() && std::fabs(*actual - std::atof(expected.c_str())) < 1e-9;
}

static std::string TwoDigits(int value) {
	char buffer[8];
	std::snprintf(buffer, sizeof(buffer), "%02d", value);
	return buffer;
}

// ---- Individual lines, including the awkward forms found in real NBM files
static void CheckLines() {
	IdxEntry e;
	std::string error;

	Check(ParseIdxLine("133:123034124:d=2026102300:TMP:2 m above ground:1 hour fcst:", e, error), "plain line");
	Check(e.message_number == 133 && e.byte_offset == 123034124 && e.variable == "TMP" &&
	          e.level == "2 m above ground" && e.forecast == "1 hour fcst" && e.qualifier.empty() &&
	          e.step_hours == 1 && !e.percentile && !e.threshold_lower && !e.threshold_upper,
	      "plain line fields");
	Check(e.year == 2026 && e.month == 10 && e.day == 23 && e.hour == 0 && e.minute == 0, "reference time");
	Check(e.Inventory() == "TMP:2 m above ground:1 hour fcst", "inventory without qualifier");

	Check(ParseIdxLine("134:125133436:d=2026102300:TMP:2 m above ground:1 hour fcst:ens std dev", e, error),
	      "line without trailing colon");
	Check(e.qualifier == "ens std dev" && e.Inventory() == "TMP:2 m above ground:1 hour fcst:ens std dev",
	      "qualifier without trailing colon");

	Check(ParseIdxLine("5:100:d=2026102300:TMP:2 m above ground:1 hour fcst:50% level", e, error), "percentile");
	Check(e.percentile && *e.percentile == 50.0, "percentile value");
	Check(ParseIdxLine("5:100:d=2026102300:TMP:2 m above ground:1 hour fcst:nan% level", e, error),
	      "non-finite percentile line");
	Check(!e.percentile, "non-finite percentile is ignored");
	Check(ParseIdxLine("6:200:d=2026102300:TMP:2 m above ground:1 hour fcst:prob >inf", e, error),
	      "non-finite probability line");
	Check(!e.threshold_lower && !e.threshold_upper, "non-finite probability threshold is ignored");

	Check(ParseIdxLine("6:200:d=2026102300:VIS:surface:1 hour fcst:prob <304.8:prob fcst 3/7:probability forecast", e,
	                   error),
	      "probability with colons in the qualifier");
	Check(e.qualifier == "prob <304.8:prob fcst 3/7:probability forecast" && !e.threshold_lower && e.threshold_upper &&
	          *e.threshold_upper == 304.8,
	      "upper threshold");

	Check(ParseIdxLine("7:300:d=2026102300:APCP:surface:0-1 hour acc fcst:prob >=1 <2:prob fcst 1/1", e, error),
	      "probability interval");
	Check(e.threshold_lower && *e.threshold_lower == 1.0 && e.threshold_upper && *e.threshold_upper == 2.0 &&
	          e.step_hours == 1,
	      "interval bounds, and an accumulation is valid at the end of its interval");

	Check(ParseIdxLine("8:400:d=2026102300:APCP:surface:0-1 hour acc fcst:prob >0.00254:prob fcst 255/255", e, error),
	      "probability with a decimal threshold");
	Check(e.threshold_lower && std::fabs(*e.threshold_lower - 0.00254) < 1e-12 && !e.threshold_upper, "lower only");

	Check(ParseIdxLine("9:500:d=2026102300:TMP:2 m above ground:anl", e, error), "forecast with no trailing colon");
	Check(e.forecast == "anl" && e.step_hours == 0 && e.qualifier.empty(), "analysis step is zero");

	Check(ParseIdxLine("10:600:d=2026102300:var discipline=0 center=7 local_table=1 parmcat=0 parm=206:reserved:1 hour "
	                   "fcst:\r",
	                   e, error),
	      "unnamed variable and CRLF");
	Check(e.variable == "var discipline=0 center=7 local_table=1 parmcat=0 parm=206" && e.level == "reserved" &&
	          e.forecast == "1 hour fcst",
	      "unnamed variable fields");

	Check(ParseIdxLine("11:700:d=202610230630:TMP:2 m above ground:anl:", e, error) && e.hour == 6 && e.minute == 30,
	      "reference time with minutes");

	// Interval fields are valid at the end of the interval
	const struct {
		const char *forecast;
		int64_t step; // -1: no step
	} intervals[] = {{"0-1 hour acc fcst", 1},
	                 {"6-12 hour max fcst", 12},
	                 {"0-6 hour ave fcst", 6},
	                 {"1-2 hour missing fcst", 2},
	                 {"0-1 hour acc@(fcst,dt=1 hour),missing=0", 1},
	                 {"12-12 hour acc fcst", 12},
	                 {"0-1000000 hour acc fcst", 1000000},
	                 {"0-1000001 hour acc fcst", -1}, // beyond the supported range
	                 {"6-3 hour acc fcst", -1},       // backwards
	                 {"0-1 day acc fcst", -1},        // not hours
	                 {"0-30 min acc fcst", -1},
	                 {"0-x hour acc fcst", -1},
	                 {"-1-2 hour acc fcst", -1},
	                 {"0-1hour acc fcst", -1},
	                 {"0- hour acc fcst", -1},
	                 {"0-1 hours acc fcst", -1},
	                 {"1 hour fcst", 1}, // plain steps are unchanged
	                 {"anl", 0}};
	for (const auto &c : intervals) {
		IdxEntry entry;
		entry.forecast = c.forecast;
		IdxAnalyze(entry);
		Check(c.step < 0 ? !entry.step_hours.has_value()
		                 : (entry.step_hours.has_value() && *entry.step_hours == c.step),
		      std::string("step of '") + c.forecast + "'");
	}

	// Malformed input is rejected with a message, not parsed into nonsense
	Check(!ParseIdxLine("1:0:2026102300:TMP:2 m above ground:1 hour fcst:", e, error) &&
	          error.find("reference time") != std::string::npos,
	      "missing d=");
	Check(!ParseIdxLine("1:abc:d=2026102300:TMP:surface:anl:", e, error) &&
	          error.find("byte offset") != std::string::npos,
	      "non-numeric offset");
	Check(!ParseIdxLine("1.2:0:d=2026102300:TMP:surface:anl:", e, error) &&
	          error.find("not supported") != std::string::npos,
	      "n.m message number");
	Check(!ParseIdxLine("1:0:d=2026102300:TMP", e, error), "too few fields");
	Check(!ParseIdxLine("1:0:d=2026132300:TMP:surface:anl:", e, error), "invalid month");
	Check(!ParseIdxLine("1:0:d=2026023100:TMP:surface:anl:", e, error), "31 February");
	Check(!ParseIdxLine("1:0:d=2027022900:TMP:surface:anl:", e, error), "29 February in a common year");
	Check(ParseIdxLine("1:0:d=2028022900:TMP:surface:anl:", e, error), "29 February in a leap year");
	Check(!ParseIdxLine("1:0:d=2026043100:TMP:surface:anl:", e, error), "31 April");
	Check(!ParseIdxLine("1:0:d=-123023100:TMP:surface:anl:", e, error), "a negative year");
	Check(!ParseIdxLine("1:0:d=+026102300:TMP:surface:anl:", e, error), "a plus sign in the date");
	Check(!ParseIdxLine("1:0:d=2026 02300:TMP:surface:anl:", e, error), "a space in the date");
	Check(!ParseIdxLine(" 5:0:d=2026102300:TMP:surface:anl:", e, error), "white space before the message number");
	Check(!ParseIdxLine("+5:0:d=2026102300:TMP:surface:anl:", e, error), "a plus sign before the message number");
	Check(!ParseIdxLine("5: 10:d=2026102300:TMP:surface:anl:", e, error), "white space before the byte offset");

	std::vector<IdxEntry> entries;
	Check(!ParseIdx("", 100, entries, error) && error.find("no message entries") != std::string::npos,
	      "empty inventory is invalid");
	Check(!ParseIdx("\r\n\n", 100, entries, error) && error.find("no message entries") != std::string::npos,
	      "blank inventory is invalid");
	Check(!ParseIdx("1:100:d=2026102300:A:l:anl:\n2:100:d=2026102300:B:l:anl:\n", -1, entries, error) &&
	          error.find("line 2") != std::string::npos,
	      "offsets must increase");
	Check(ParseIdx("1:0:d=2026102300:A:l:anl:\r\n\r\n2:50:d=2026102300:B:l:anl:\r\n", 120, entries, error) &&
	          entries.size() == 2 && entries[0].byte_length == 50 && entries[1].byte_length == 70,
	      "CRLF and blank lines, last length from file size");
	Check(ParseIdx("1:0:d=2026102300:A:l:anl:\n2:50:d=2026102300:B:l:anl:\n", -1, entries, error) &&
	          entries[1].byte_length == -1,
	      "last length unknown without a file size");
	Check(!ParseIdx("1:0:d=2026102300:A:l:anl:\n2:50:d=2026102300:B:l:anl:\n", 50, entries, error),
	      "file size must exceed the last offset");
}

// ---- The real 154-message NBM inventory against the independent expected parse
static void CheckNbmIdx() {
	std::vector<IdxEntry> entries;
	std::string error;
	const int64_t file_size = 156464859;
	Check(ParseIdx(ReadFile("fixtures/blend.t00z.core.f001.co.grib2.idx"), file_size, entries, error),
	      "parse NBM idx: " + error);
	const auto expected = ReadTsv("test/data/nbm_idx_expected.tsv");
	Check(entries.size() == expected.size() && entries.size() == 154, "NBM message count");
	for (size_t i = 0; i < entries.size() && i < expected.size(); i++) {
		const IdxEntry &e = entries[i];
		const auto &x = expected[i];
		const std::string who = "NBM message " + std::to_string(i + 1) + ": ";
		const std::string time = std::to_string(e.year) + "-" + TwoDigits(e.month) + "-" + TwoDigits(e.day) + "T" +
		                         TwoDigits(e.hour) + ":" + TwoDigits(e.minute) + ":00";
		Check(std::to_string(e.message_number) == x[0], who + "message number");
		Check(std::to_string(e.byte_offset) == x[1], who + "offset");
		Check(std::to_string(e.byte_length) == x[2], who + "length");
		Check(time == x[3], who + "reference time " + time + " vs " + x[3]);
		Check(e.variable == x[4], who + "variable");
		Check(e.level == x[5], who + "level");
		Check(e.forecast == x[6], who + "forecast");
		Check(e.qualifier == x[7], who + "qualifier '" + e.qualifier + "' vs '" + x[7] + "'");
		Check(x[8] == "NA" ? !e.step_hours.has_value()
		                   : (e.step_hours.has_value() && std::to_string(*e.step_hours) == x[8]),
		      who + "step hours");
		Check(SameOptionalDouble(e.percentile, x[9]), who + "percentile");
		Check(SameOptionalDouble(e.threshold_lower, x[10]), who + "lower threshold");
		Check(SameOptionalDouble(e.threshold_upper, x[11]), who + "upper threshold");
	}

	// Facts established while designing the index, from the real file
	int plain = 0, percentile = 0, probability = 0, std_dev = 0, bounded = 0, reserved = 0;
	for (const IdxEntry &e : entries) {
		plain += e.qualifier.empty();
		percentile += e.percentile.has_value();
		probability += e.qualifier.compare(0, 4, "prob") == 0;
		std_dev += e.qualifier == "ens std dev";
		bounded += e.threshold_lower.has_value() || e.threshold_upper.has_value();
		reserved += e.level == "reserved";
	}
	Check(plain == 52 && percentile == 58 && probability == 37 && std_dev == 6, "qualifier category counts");
	Check(bounded == 36, "36 of the 37 probability qualifiers carry a threshold (one is just 'probability forecast')");
	Check(reserved == 9, "levels named 'reserved'");
	int repeated = 0;
	for (size_t i = 0; i < entries.size(); i++) {
		for (size_t j = i + 1; j < entries.size(); j++) {
			repeated += entries[i].Inventory() == entries[j].Inventory();
		}
	}
	Check(repeated > 0, "inventory text is not unique: message number is the only key");
}

// Walk a file message by message using only the 16-byte indicator sections
static std::vector<std::pair<int64_t, int64_t>> HopMessages(const std::string &data) {
	std::vector<std::pair<int64_t, int64_t>> spans;
	size_t pos = 0;
	while (pos < data.size()) {
		MessageSummary summary;
		size_t needed = 0;
		std::string error;
		const auto *bytes = reinterpret_cast<const uint8_t *>(data.data()) + pos;
		if (ParseIndicator(bytes, data.size() - pos, summary, needed, error) != SectionParseResult::OK) {
			Check(false, "hop at byte " + std::to_string(pos) + ": " + error);
			break;
		}
		spans.emplace_back(static_cast<int64_t>(pos), static_cast<int64_t>(summary.total_length));
		pos += summary.total_length;
	}
	return spans;
}

// ---- The multi-message fixture: sidecar offsets must agree with the message boundaries found by hopping
static void CheckMulti() {
	const std::string data = ReadFile("test/data/multi.grib2");
	std::vector<IdxEntry> entries;
	std::string error;
	Check(ParseIdx(ReadFile("test/data/multi.grib2.idx"), static_cast<int64_t>(data.size()), entries, error),
	      "parse multi idx: " + error);
	const auto spans = HopMessages(data);
	Check(spans.size() == 4 && entries.size() == 4, "multi fixture has four messages");
	for (size_t i = 0; i < spans.size() && i < entries.size(); i++) {
		Check(entries[i].byte_offset == spans[i].first && entries[i].byte_length == spans[i].second,
		      "multi message " + std::to_string(i + 1) + " offset and length agree with the indicator sections");
	}
	Check(entries.size() == 4 && entries[0].variable == "CAPE" && entries[3].forecast == "anl", "multi idx content");
}

// ---- Section headers against ecCodes, including parsing from short prefixes
static void CheckSections() {
	for (const auto &row : ReadTsv("test/data/sections_reference.tsv")) {
		const std::string &path = row[0];
		const std::string data = ReadFile(path);
		const auto *bytes = reinterpret_cast<const uint8_t *>(data.data());

		// Grow the prefix until the parser is satisfied, the way a ranged reader would
		size_t available = 16;
		MessageSummary summary;
		SectionParseResult result = SectionParseResult::NEED_MORE;
		std::string error;
		int rounds = 0;
		while (result == SectionParseResult::NEED_MORE && rounds++ < 20) {
			summary = MessageSummary();
			size_t needed = 0;
			result = ParseMessageSections(bytes, std::min(available, data.size()), summary, needed, error);
			if (result == SectionParseResult::NEED_MORE) {
				Check(needed > available, path + ": needed bytes must grow");
				available = needed;
			}
		}
		Check(result == SectionParseResult::OK, path + ": sections parse: " + error);
		Check(available < 1000, path + ": the header prefix is small (" + std::to_string(available) + " bytes)");

		Check(summary.edition == 2, path + ": edition");
		Check(std::to_string(summary.discipline) == row[1], path + ": discipline");
		Check(std::to_string(summary.total_length) == row[2] && summary.total_length == data.size(),
		      path + ": total length");
		Check(std::to_string(summary.year) == row[3] && std::to_string(summary.month) == row[4] &&
		          std::to_string(summary.day) == row[5] && std::to_string(summary.hour) == row[6] &&
		          std::to_string(summary.minute) == row[7],
		      path + ": reference time");
		Check(std::to_string(summary.grid_template) == row[8], path + ": grid template");
		Check(std::to_string(summary.grid_points) == row[9], path + ": grid points");
		Check(std::to_string(summary.product_template) == row[10], path + ": product template");
		Check(std::to_string(summary.parameter_category) == row[11], path + ": parameter category");
		Check(std::to_string(summary.parameter_number) == row[12], path + ": parameter number");
		Check(std::to_string(summary.data_template) == row[13], path + ": data representation template");
		Check(std::to_string(summary.data_points) == row[14], path + ": data points");
		const char *packing_name = DataTemplateName(summary.data_template);
		Check(packing_name != nullptr && row[15] == packing_name, path + ": packing type name");
	}

	// Every packing template ecCodes can encode on a grid, including ones no fixture uses (JPEG 2000, CCSDS, ...)
	const auto templates = ReadTsv("test/data/packing_templates.tsv");
	Check(templates.size() >= 8, "packing template reference has entries");
	for (const auto &row : templates) {
		const char *name = DataTemplateName(std::atoi(row[0].c_str()));
		Check(name != nullptr && row[1] == name, "packing name for template " + row[0] + " (" + row[1] + ")");
	}
	Check(DataTemplateName(9999) == nullptr, "unknown packing templates have no name");

	// Input that is not a GRIB2 message
	MessageSummary summary;
	size_t needed = 0;
	std::string error;
	const uint8_t not_grib[32] = {'N', 'O', 'P', 'E'};
	Check(ParseMessageSections(not_grib, sizeof(not_grib), summary, needed, error) == SectionParseResult::INVALID,
	      "not a GRIB message");
	const uint8_t tiny[4] = {'G', 'R', 'I', 'B'};
	Check(ParseMessageSections(tiny, sizeof(tiny), summary, needed, error) == SectionParseResult::NEED_MORE &&
	          needed == 16,
	      "too short for an indicator section");
	uint8_t edition1[16] = {'G', 'R', 'I', 'B', 0, 0, 0, 1};
	Check(ParseMessageSections(edition1, sizeof(edition1), summary, needed, error) == SectionParseResult::INVALID &&
	          error.find("edition") != std::string::npos,
	      "GRIB edition 1 is rejected");

	// 14-digit reference time (d=YYYYMMDDHHMMSS) in .idx
	IdxEntry sec_entry;
	Check(ParseIdxLine("1:0:d=20261023001530:TMP:2 m above ground:1 hour fcst:", sec_entry, error),
	      "d=YYYYMMDDHHMMSS is accepted");
	Check(sec_entry.hour == 0 && sec_entry.minute == 15, "d=YYYYMMDDHHMMSS hour and minute");
	Check(!ParseIdxLine("1:0:d=20261023001560:TMP:2 m above ground:1 hour fcst:", sec_entry, error),
	      "d=YYYYMMDDHHMMSS with second=60 is rejected");

	// Message missing Section 3 before Section 5 must be rejected by ParseMessageSections
	uint8_t missing_s3[64] = {0};
	std::memcpy(missing_s3, "GRIB", 4);
	missing_s3[7] = 2;
	missing_s3[15] = 64; // total_length = 64
	// Section 1 at offset 16, length 21
	missing_s3[19] = 21;
	missing_s3[20] = 1;
	missing_s3[28] = 2026 >> 8;
	missing_s3[29] = 2026 & 0xff;
	missing_s3[30] = 10;
	missing_s3[31] = 23;
	// Section 4 at offset 37, length 11
	missing_s3[40] = 11;
	missing_s3[41] = 4;
	// Section 5 at offset 48, length 12
	missing_s3[51] = 12;
	missing_s3[52] = 5;
	std::memcpy(missing_s3 + 60, "7777", 4);
	Check(ParseMessageSections(missing_s3, sizeof(missing_s3), summary, needed, error) == SectionParseResult::INVALID,
	      "message missing section 3 before section 5 is rejected");
}

//! Runs RunJobsInOrder over `count` jobs. A job whose index is in `failing` throws "job <index>"; `sleep_ms[index]`
//! (when listed) delays a job before it runs or throws. Returns the message of the exception that came out ("" when
//! none did) and fills `ran` with the indices that started.
static std::string RunJobs(size_t count, size_t max_parallel, const std::vector<size_t> &failing,
                           const std::vector<std::pair<size_t, int>> &sleep_ms, std::vector<size_t> &ran,
                           int default_sleep_ms = 0) {
	std::mutex lock;
	try {
		RunJobsInOrder(count, max_parallel, [&](size_t i) {
			{
				std::lock_guard<std::mutex> guard(lock);
				ran.push_back(i);
			}
			int sleep = default_sleep_ms;
			for (const auto &entry : sleep_ms) {
				if (entry.first == i) {
					sleep = entry.second;
				}
			}
			if (sleep > 0) {
				std::this_thread::sleep_for(std::chrono::milliseconds(sleep));
			}
			if (std::find(failing.begin(), failing.end(), i) != failing.end()) {
				throw std::runtime_error("job " + std::to_string(i));
			}
		});
	} catch (const std::exception &e) {
		return e.what();
	}
	return "";
}

static void CheckRunJobs() {
	std::vector<size_t> ran;

	// Nothing to do, and a thread count of zero
	Check(RunJobs(0, 4, {}, {}, ran).empty() && ran.empty(), "no jobs run no job");
	ran.clear();
	Check(RunJobs(3, 0, {}, {}, ran).empty() && ran.size() == 3, "a thread count of zero still runs the jobs");

	// One thread, no failure: every job runs, in order
	ran.clear();
	Check(RunJobs(10, 1, {}, {}, ran).empty(), "no error without a failing job");
	bool in_order = ran.size() == 10;
	for (size_t i = 0; i < ran.size(); i++) {
		in_order = in_order && ran[i] == i;
	}
	Check(in_order, "one thread runs every job in order");

	// One thread: the jobs after the failing one are skipped. This is the default for read_grib2 and grib2_index, where
	// a failure used to be reported only after every remaining file had been indexed.
	ran.clear();
	Check(RunJobs(10, 1, {3}, {}, ran) == "job 3", "the failing job's error is rethrown");
	Check(ran.size() == 4 && ran.back() == 3,
	      "jobs after the failing one are not started (ran " + std::to_string(ran.size()) + " of 10)");

	// One thread, two failures: the first one wins and the second never runs
	ran.clear();
	Check(RunJobs(10, 1, {3, 6}, {}, ran) == "job 3" && ran.size() == 4, "the earlier of two failures is reported");

	// Several threads: when a later job fails first, the earlier failure is still the one reported, and the jobs before
	// it still run. Job 1 is slow and fails; job 2 fails at once.
	for (int round = 0; round < 3; round++) {
		ran.clear();
		const std::string error = RunJobs(8, 4, {1, 2}, {{1, 60}}, ran);
		Check(error == "job 1",
		      "the lowest failing index is reported even if a later job failed first (got '" + error + "')");
		Check(std::find(ran.begin(), ran.end(), 0) != ran.end() && std::find(ran.begin(), ran.end(), 1) != ran.end(),
		      "the jobs before the failure ran");
	}

	// Several threads: after a failure early in a long list, the rest are not started
	ran.clear();
	const std::string error = RunJobs(100000, 4, {5}, {}, ran, 1);
	Check(error == "job 5", "a failure in a long list is rethrown");
	Check(ran.size() < 5000,
	      "a long list stops soon after a failure (ran " + std::to_string(ran.size()) + " of 100000)");

	// Several threads, no failure: every job runs exactly once
	ran.clear();
	Check(RunJobs(1000, 8, {}, {}, ran).empty() && ran.size() == 1000, "every job runs");
	std::sort(ran.begin(), ran.end());
	bool each_once = true;
	for (size_t i = 0; i < ran.size(); i++) {
		each_once = each_once && ran[i] == i;
	}
	Check(each_once, "no job runs twice");
}

static void CheckNumberSyntax() {
	const auto percentile = [](const char *qualifier) {
		IdxEntry e;
		e.qualifier = qualifier;
		IdxAnalyze(e);
		return e.percentile;
	};
	const auto bounds = [](const char *qualifier) {
		IdxEntry e;
		e.qualifier = qualifier;
		IdxAnalyze(e);
		return std::make_pair(e.threshold_lower, e.threshold_upper);
	};
	Check(percentile("50% level") && *percentile("50% level") == 50.0, "plain percentile");
	Check(percentile("2.5% level") && *percentile("2.5% level") == 2.5, "decimal percentile");
	Check(percentile("1e1% level") && *percentile("1e1% level") == 10.0, "exponent percentile");
	Check(!percentile(" 50% level"), "percentile with a leading space is refused");
	Check(!percentile("+5% level"), "percentile with a leading plus is refused");
	Check(!percentile("0x10% level"), "hexadecimal percentile is refused");
	Check(!percentile("nan% level") && !percentile("inf% level"), "nan and inf percentiles are refused");
	Check(!percentile("5 0% level") && !percentile("5%% level") && !percentile("% level"),
	      "malformed percentiles are refused");
	Check(bounds("prob >12.7:prob fcst 255/255").first && *bounds("prob >12.7:prob fcst 255/255").first == 12.7,
	      "lower bound");
	Check(bounds("prob <-10").second && *bounds("prob <-10").second == -10.0, "negative upper bound");
	Check(bounds("prob >1e-05").first && *bounds("prob >1e-05").first == 1e-05, "small bound written with an exponent");
	Check(bounds("prob >1e+06").first && *bounds("prob >1e+06").first == 1e+06, "large bound written with an exponent");
	Check(!bounds("prob >+5").first && !bounds("prob >+5").second, "bound with a leading plus is refused");
	Check(!bounds("prob >0x10").first, "hexadecimal bound is refused");
	Check(!bounds("prob >nan").first && !bounds("prob >inf").first, "nan and inf bounds are refused");
	const auto both = bounds("prob >=1 <2");
	Check(both.first && *both.first == 1.0 && both.second && *both.second == 2.0, "both bounds still parse");
}

static void CheckSidecarPath() {
	Check(IdxSidecarPath("data/blend.t00z.core.f001.co.grib2") == "data/blend.t00z.core.f001.co.grib2.idx",
	      "a local path gets .idx appended");
	Check(IdxSidecarPath("s3://bucket/key.grib2") == "s3://bucket/key.grib2.idx", "an s3 path gets .idx appended");
	Check(IdxSidecarPath("https://host/a/f.grib2") == "https://host/a/f.grib2.idx", "a plain URL gets .idx appended");
	Check(IdxSidecarPath("https://host/a/f.grib2?sv=2024&sig=abc%3D") ==
	          "https://host/a/f.grib2.idx?sv=2024&sig=abc%3D",
	      "a URL with a query string gets .idx before the query");
	Check(IdxSidecarPath("HTTP://host/f.grib2?x=1") == "HTTP://host/f.grib2.idx?x=1",
	      "the scheme is matched ignoring case");
	Check(IdxSidecarPath("https://host/f.grib2?") == "https://host/f.grib2.idx?", "an empty query string is kept");
	Check(IdxSidecarPath("https://host/f.grib2?a=b?c") == "https://host/f.grib2.idx?a=b?c",
	      "only the first question mark starts the query");
	Check(IdxSidecarPath("local/what?.grib2") == "local/what?.grib2.idx",
	      "a question mark in a local name is part of the name");
	Check(IdxSidecarPath("s3://bucket/what?.grib2") == "s3://bucket/what?.grib2.idx",
	      "a question mark in an s3 key is part of the key");
	Check(IdxSidecarPath("http") == "http.idx" && IdxSidecarPath("") == ".idx", "short and empty paths are handled");
}

int main() {
	CheckRunJobs();
	CheckNumberSyntax();
	CheckSidecarPath();
	CheckLines();
	CheckNbmIdx();
	CheckMulti();
	CheckSections();
	std::printf("checks=%d failures=%d\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
