// Standalone check (no DuckDB, no ecCodes) of CheckDataRepresentation: every valid message in the test files must be
// accepted, and corrupt data representation parameters must be refused before they reach ecCodes.
//
//   g++ -std=c++17 -O2 -I src/include test/cpp/data_repr_check.cpp -o /tmp/data_repr_check && /tmp/data_repr_check
// Run from the repository root.

#include "grib2_message.hpp"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

using namespace duckdb;

static int checks = 0;
static int failures = 0;

static void Check(bool ok, const std::string &what) {
	checks++;
	if (!ok) {
		failures++;
		std::cout << "FAIL: " << what << "\n";
	}
}

static std::vector<uint8_t> ReadFile(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

//! Offsets of the messages in a file
static std::vector<size_t> MessageStarts(const std::vector<uint8_t> &file) {
	std::vector<size_t> starts;
	size_t pos = 0;
	while (pos + 16 <= file.size() && std::memcmp(file.data() + pos, "GRIB", 4) == 0) {
		starts.push_back(pos);
		pos += static_cast<size_t>(ReadBigEndian64(file.data() + pos + 8));
	}
	return starts;
}

//! Screening exactly as OpenGribMessage does it; true when the message may go on to ecCodes
static bool Accepted(const std::vector<uint8_t> &msg, std::string &error) {
	return ScreenMessage(msg.data(), msg.size(), error);
}

//! Checks that a message is accepted. `what` is prefixed to the screening error on failure. The error is read only
//! after Accepted has run: writing Check(Accepted(msg, error), "..." + error) reads `error` in an unspecified order
//! relative to the call and reported empty or stale text.
static void CheckAccepted(const std::vector<uint8_t> &msg, const std::string &what) {
	std::string error;
	const bool ok = Accepted(msg, error);
	Check(ok, what + error);
}

//! Checks that a message is refused, and that the error mentions `expected` (when not empty).
static void CheckRefused(const std::vector<uint8_t> &msg, const std::string &what, const std::string &expected = "") {
	std::string error;
	const bool ok = Accepted(msg, error);
	Check(!ok, what + " was not refused");
	if (!ok && !expected.empty()) {
		Check(error.find(expected) != std::string::npos,
		      what + ": expected an error mentioning '" + expected + "', got: " + error);
	}
}

static size_t FindSection(const std::vector<uint8_t> &msg, int number) {
	size_t pos = 16;
	while (pos + 5 <= msg.size()) {
		if (msg[pos + 4] == number && std::memcmp(msg.data() + pos, "7777", 4) != 0) {
			return pos;
		}
		pos += ReadBigEndian32(msg.data() + pos);
	}
	return 0;
}

static void Put32(std::vector<uint8_t> &msg, size_t at, uint32_t value) {
	for (int b = 0; b < 4; b++) {
		msg[at + b] = static_cast<uint8_t>(value >> (8 * (3 - b)));
	}
}

//! Rebuilds a message from the sections of `base` named in `order` (a section number may be listed twice or left out),
//! followed by the end section, with the total length fixed up.
static std::vector<uint8_t> Assemble(const std::vector<uint8_t> &base, const std::vector<int> &order) {
	std::vector<uint8_t> msg(base.begin(), base.begin() + 16);
	for (const int number : order) {
		const size_t start = FindSection(base, number);
		if (start == 0) {
			continue;
		}
		msg.insert(msg.end(), base.begin() + start, base.begin() + start + ReadBigEndian32(&base[start]));
	}
	msg.insert(msg.end(), {'7', '7', '7', '7'});
	for (int b = 0; b < 8; b++) {
		msg[8 + b] = static_cast<uint8_t>(static_cast<uint64_t>(msg.size()) >> (8 * (7 - b)));
	}
	return msg;
}

//! Rebuilds a message with a section 5 of template 5.0 (simple packing) and a section 7 of `payload_bytes` zero bytes,
//! keeping sections 0-4 and 6 of `base`. Only the screen sees these messages, so the payload need not decode.
static std::vector<uint8_t> BuildSimplePacked(const std::vector<uint8_t> &base, uint32_t values, uint8_t bits,
                                              size_t payload_bytes) {
	const size_t s5 = FindSection(base, 5), s6 = FindSection(base, 6), s7 = FindSection(base, 7);
	std::vector<uint8_t> msg(base.begin(), base.begin() + s5);
	// Section 6 keeps indicator 255 (no bitmap), so every grid point takes one coded value and the screen requires
	// the grid point count to equal the declared value count. Make the grid (section 3, octets 7-10) match.
	Put32(msg, FindSection(base, 3) + 6, values);
	std::vector<uint8_t> section5(21, 0);
	Put32(section5, 0, 21);
	section5[4] = 5;
	Put32(section5, 5, values);
	// octets 10-11 template 0 and 12-18 reference value, scale factors: left zero
	section5[19] = bits;
	msg.insert(msg.end(), section5.begin(), section5.end());
	msg.insert(msg.end(), base.begin() + s6, base.begin() + s7);
	std::vector<uint8_t> section7(5 + payload_bytes, 0);
	Put32(section7, 0, static_cast<uint32_t>(section7.size()));
	section7[4] = 7;
	msg.insert(msg.end(), section7.begin(), section7.end());
	msg.insert(msg.end(), {'7', '7', '7', '7'});
	for (int b = 0; b < 8; b++) { // total length in section 0, octets 9-16
		msg[8 + b] = static_cast<uint8_t>(static_cast<uint64_t>(msg.size()) >> (8 * (7 - b)));
	}
	return msg;
}

int main() {
	const char *files[] = {"fixtures/nbm_msg.grib2",
	                       "fixtures/nbm_complex_msg.grib2",
	                       "fixtures/nbm_ak_msg.grib2",
	                       "fixtures/nbm_hi_msg.grib2",
	                       "fixtures/nbm_gu_msg.grib2",
	                       "fixtures/nbm_pr_msg.grib2",
	                       "test/data/multi.grib2",
	                       "test/data/masked_gu.grib2",
	                       "test/data/sample.grib2",
	                       "test/data/stale.grib2",
	                       "fixtures/hrrr_msg90_csnow_simple_const.grib2",
	                       "fixtures/hrrr_msg166_icec_spatial.grib2",
	                       "fixtures/hrrr_msg70_snod_spatial.grib2",
	                       "test/data/simple_window.grib2",
	                       "test/data/simple_bitmap.grib2",
	                       "test/data/simple_9999.grib2",
	                       "test/data/degenerate_lambert.grib2"}; // structurally valid; its grid is refused later
	int messages = 0;
	std::vector<uint8_t> complex_spatial; // template 5.3, used for the corruption cases
	std::vector<uint8_t> complex_plain;   // template 5.2
	for (const char *path : files) {
		const std::vector<uint8_t> file = ReadFile(path);
		Check(!file.empty(), std::string("cannot read ") + path);
		const std::vector<size_t> starts = MessageStarts(file);
		for (size_t index = 0; index < starts.size(); index++) {
			const size_t length = static_cast<size_t>(ReadBigEndian64(file.data() + starts[index] + 8));
			const std::vector<uint8_t> msg(file.begin() + starts[index], file.begin() + starts[index] + length);
			std::string error;
			CheckAccepted(msg,
			              std::string(path) + " message " + std::to_string(index + 1) + " is valid but was refused: ");
			messages++;
			MessageSummary summary;
			size_t needed = 0;
			std::string unused;
			if (ParseMessageSections(msg.data(), msg.size(), summary, needed, unused) == SectionParseResult::OK) {
				if (summary.data_template == 3 && complex_spatial.empty() && msg.size() < 100000) {
					complex_spatial = msg;
				}
				if (summary.data_template == 2 && complex_plain.empty()) {
					complex_plain = msg;
				}
			}
		}
	}
	Check(messages >= 20, "expected at least 20 messages in the test files, saw " + std::to_string(messages));
	Check(!complex_spatial.empty() && !complex_plain.empty(), "need a 5.2 and a 5.3 message among the test files");

	const struct {
		const char *what;
		size_t offset; // within section 5
		uint32_t value;
		int width; // bytes
	} corruptions[] = {
	    {"bits per value of 200", 19, 200, 1},
	    {"group count of 4 billion", 31, 0xFFFFFFFFu, 4},
	    {"group count above the number of values", 31, 0x7FFFFFFF, 4},
	    {"group width reference of 105", 35, 105, 1},
	    {"group width bits of 200", 36, 200, 1},
	    {"group length bits of 200", 46, 200, 1},
	};
	for (const auto &base : {complex_spatial, complex_plain}) {
		const size_t section5 = FindSection(base, 5);
		for (const auto &c : corruptions) {
			std::vector<uint8_t> msg = base;
			if (c.width == 4) {
				Put32(msg, section5 + c.offset, c.value);
			} else {
				msg[section5 + c.offset] = static_cast<uint8_t>(c.value);
			}
			std::string error;
			Check(!Accepted(msg, error), std::string("corruption not refused: ") + c.what);
			Check(!error.empty(), std::string("no error text for: ") + c.what);
		}
	}
	{ // spatial differencing parameters (5.3 only)
		const size_t section5 = FindSection(complex_spatial, 5);
		for (const uint8_t order : {uint8_t(3), uint8_t(255)}) {
			std::vector<uint8_t> msg = complex_spatial;
			msg[section5 + 47] = order;
			std::string error;
			Check(!Accepted(msg, error), "spatial differencing order " + std::to_string(order) + " not refused");
		}
		std::vector<uint8_t> msg = complex_spatial;
		msg[section5 + 48] = 200;
		std::string error;
		Check(!Accepted(msg, error), "200 octets per extra descriptor not refused");
	}
	{ // a data section too short for the group tables it claims
		std::vector<uint8_t> msg = complex_spatial;
		const size_t section7 = FindSection(msg, 7);
		Put32(msg, section7, 5 + 8); // section 7 with an 8 byte payload
		msg.resize(section7 + 5 + 8 + 4);
		std::memcpy(msg.data() + msg.size() - 4, "7777", 4);
		for (int b = 0; b < 8; b++) {
			msg[8 + b] = static_cast<uint8_t>(static_cast<uint64_t>(msg.size()) >> (8 * (7 - b)));
		}
		std::string error;
		Check(!Accepted(msg, error), "a section 7 too short for the group tables was not refused");
	}
	{ // layout: the cases that made ecCodes abort or crash when they reached it
		const std::vector<uint8_t> masked = ReadFile("test/data/masked_gu.grib2");
		Check(!masked.empty(), "cannot read test/data/masked_gu.grib2");
		const size_t section6 = FindSection(masked, 6);
		std::string error;
		CheckAccepted(masked, "the masked fixture is valid: ");
		{ // the bitmap section length cut from 4663 to 55 bytes: the next 'section' starts inside the bitmap
			std::vector<uint8_t> msg = masked;
			Put32(msg, section6, 55);
			Check(!Accepted(msg, error), "a section 6 shortened below its bitmap was not refused");
		}
		{ // a bitmap with fewer bits than grid points (section 6 shrunk consistently, rest of the message moved up)
			std::vector<uint8_t> msg = masked;
			const size_t old_length = ReadBigEndian32(&msg[section6]);
			Put32(msg, section6, 7); // one bitmap byte
			msg.erase(msg.begin() + section6 + 7, msg.begin() + section6 + old_length);
			for (int b = 0; b < 8; b++) {
				msg[8 + b] = static_cast<uint8_t>(static_cast<uint64_t>(msg.size()) >> (8 * (7 - b)));
			}
			Check(!Accepted(msg, error), "a bitmap shorter than the grid was not refused");
		}
		{ // no closing 7777
			std::vector<uint8_t> msg = masked;
			msg[msg.size() - 1] = '8';
			Check(!Accepted(msg, error), "a message without the 7777 end section was not refused");
		}
		{ // the indicator claims more bytes than were supplied
			std::vector<uint8_t> msg = masked;
			msg.resize(msg.size() - 10);
			Check(!Accepted(msg, error), "a message shorter than its declared length was not refused");
		}
		{ // headers the section parser cannot finish are refused, not left to ecCodes
			for (const size_t keep : {size_t(16), size_t(40), size_t(100)}) {
				std::vector<uint8_t> msg = masked;
				msg.resize(keep);
				Check(!Accepted(msg, error), "a message cut to " + std::to_string(keep) + " bytes was not refused");
				Check(!error.empty(), "no error text for a message cut to " + std::to_string(keep) + " bytes");
			}
		}
		{ // GRIB edition 1
			std::vector<uint8_t> msg = masked;
			msg[7] = 1;
			Check(!Accepted(msg, error), "a GRIB edition 1 message was not refused");
		}
		{ // section 1 with an impossible length
			for (const uint32_t length : {uint32_t(0), uint32_t(2), uint32_t(0xFFFFFFFFu)}) {
				std::vector<uint8_t> msg = masked;
				Put32(msg, 16, length);
				Check(!Accepted(msg, error), "section 1 with length " + std::to_string(length) + " was not refused");
			}
		}
		{ // extra bytes after the message (the first message in a buffer is used) are fine
			std::vector<uint8_t> msg = masked;
			msg.insert(msg.end(), masked.begin(), masked.end());
			CheckAccepted(msg, "a message followed by another one was refused: ");
		}
		{ // a section number that does not exist
			std::vector<uint8_t> msg = masked;
			msg[section6 + 4] = 9;
			Check(!Accepted(msg, error), "an unknown section number was not refused");
		}
	}
	{ // template 5.0 (simple packing): accepted when its declared counts fit the data section, refused otherwise
		const std::vector<uint8_t> base = ReadFile("fixtures/nbm_msg.grib2");
		Check(!base.empty(), "cannot read fixtures/nbm_msg.grib2");
		const uint32_t values = 1000;
		std::string error;
		CheckAccepted(BuildSimplePacked(base, values, 8, values), "valid 5.0 message refused: ");
		CheckAccepted(BuildSimplePacked(base, values, 12, values * 12 / 8), "valid 5.0 12-bit refused: ");
		CheckAccepted(BuildSimplePacked(base, values, 0, 0), "constant-field 5.0 message refused: ");
		error.clear();
		Check(!Accepted(BuildSimplePacked(base, values, 8, values - 1), error),
		      "5.0 with a short data section accepted");
		Check(error.find("too short") != std::string::npos, "unhelpful error for short 5.0 data: " + error);
		CheckRefused(BuildSimplePacked(base, values, 65, values * 9), "5.0 with 65 bits per value", "bits per value");
		CheckRefused(BuildSimplePacked(base, 0xFFFFFFFFu, 64, 1024), "5.0 with 4 billion values", "limit");
	}
	{ // An explicit bitmap may not mark more cells as holding data than section 5 declares values for
		for (const char *path : {"test/data/simple_bitmap.grib2", "test/data/masked_gu.grib2"}) {
			const std::vector<uint8_t> valid = ReadFile(path);
			Check(!valid.empty(), std::string("cannot read ") + path);
			const size_t section5 = FindSection(valid, 5);
			const size_t section6 = FindSection(valid, 6);
			std::string error;
			CheckAccepted(valid, std::string(path) + " is valid: ");
			// The bitmap's set bits and the declared value count agree in the real file
			uint32_t declared = ReadBigEndian32(&valid[section5 + 5]);
			uint32_t grid_points = ReadBigEndian32(&valid[FindSection(valid, 3) + 6]);
			Check(CountSetBits(&valid[section6 + 6], grid_points) == declared,
			      std::string(path) + ": set bits equal the declared number of values");
			for (const uint32_t fewer : {declared - 1, declared / 2, uint32_t(0)}) {
				std::vector<uint8_t> msg = valid;
				Put32(msg, section5 + 5, fewer);
				error.clear();
				Check(!Accepted(msg, error), std::string(path) + ": a bitmap with more set bits than the " +
				                                 std::to_string(fewer) + " declared values was accepted");
				Check(error.find("bitmap") != std::string::npos,
				      std::string(path) + ": unhelpful error for too many bitmap bits: " + error);
			}
		}
		// CountSetBits: whole bytes, a partial last byte, and bits past the count are ignored
		const uint8_t bits[] = {0xFF, 0xA5, 0xFF};
		Check(CountSetBits(bits, 0) == 0, "no bits counted");
		Check(CountSetBits(bits, 8) == 8, "one whole byte");
		Check(CountSetBits(bits, 16) == 12, "two whole bytes");
		Check(CountSetBits(bits, 12) == 10, "a partial byte: the first four bits of 0xA5 are 1010");
		Check(CountSetBits(bits, 9) == 9, "one bit of a partial byte (the leading 1 of 0xA5)");
	}
	{ // template 5.0 needs its full 21 octets
		const std::vector<uint8_t> base = ReadFile("fixtures/nbm_msg.grib2");
		std::vector<uint8_t> msg = BuildSimplePacked(base, 1000, 8, 1000);
		const size_t section5 = FindSection(msg, 5);
		std::string error;
		CheckAccepted(msg, "a 21-octet 5.0 section is accepted: ");
		msg.erase(msg.begin() + section5 + 20); // section 5 is now 20 octets: cut the last one, fix both lengths
		Put32(msg, section5, 20);
		for (int b = 0; b < 8; b++) {
			msg[8 + b] = static_cast<uint8_t>(static_cast<uint64_t>(msg.size()) >> (8 * (7 - b)));
		}
		Check(!Accepted(msg, error), "a 20-octet 5.0 section was accepted");
	}
	{ // packing templates the screen cannot validate in depth never reach ecCodes
		const std::vector<uint8_t> valid = ReadFile("fixtures/nbm_msg.grib2");
		Check(!valid.empty(), "cannot read fixtures/nbm_msg.grib2");
		const size_t section5 = FindSection(valid, 5);
		Check(section5 != 0, "no section 5 in fixtures/nbm_msg.grib2");
		for (const int tpl : {1, 4, 40, 41, 42, 50, 61, 200, 65535}) {
			std::vector<uint8_t> msg = valid;
			msg[section5 + 9] = static_cast<uint8_t>(tpl >> 8);
			msg[section5 + 10] = static_cast<uint8_t>(tpl & 0xFF);
			std::string error;
			Check(!Accepted(msg, error), "packing template 5." + std::to_string(tpl) + " was not refused");
			Check(error.find("packing template") != std::string::npos,
			      "unhelpful error for template " + std::to_string(tpl) + ": " + error);
		}
	}
	{ // A message that repeats sections 4 to 7 holds more than one field; ecCodes decodes only the first
		const std::vector<uint8_t> single = ReadFile("fixtures/hrrr_msg90_csnow_simple_const.grib2");
		const std::vector<uint8_t> multi = ReadFile("test/data/multi_field.grib2");
		Check(!single.empty() && !multi.empty(), "cannot read the single-field or multi-field message");
		std::string error;
		CheckAccepted(single, "the single-field source message was refused: ");
		error.clear();
		Check(!Accepted(multi, error), "test/data/multi_field.grib2 was accepted");
		Check(error.find("more than one field") != std::string::npos,
		      "unhelpful error for a multi-field message: " + error);
		// Repeating only the bitmap and data sections (6 and 7) is a second field too
		const size_t s6 = FindSection(single, 6);
		std::vector<uint8_t> repeated(single.begin(), single.end() - 4);
		repeated.insert(repeated.end(), single.begin() + s6, single.end() - 4);
		repeated.insert(repeated.end(), {'7', '7', '7', '7'});
		for (int b = 0; b < 8; b++) {
			repeated[8 + b] = static_cast<uint8_t>(static_cast<uint64_t>(repeated.size()) >> (8 * (7 - b)));
		}
		error.clear();
		Check(!Accepted(repeated, error), "a message that repeats sections 6 and 7 was accepted");
		Check(error.find("more than one field") != std::string::npos, "unhelpful error for repeated 6 and 7: " + error);
	}
	{ // One field is sections 5, 6, 7 in that order with nothing after the data section. ecCodes tolerates other
	  // orders, but the layout checks were written for the standard one.
		const std::vector<uint8_t> single = ReadFile("fixtures/hrrr_msg90_csnow_simple_const.grib2");
		Check(!single.empty(), "cannot read the single-field source message");
		auto section_length = [&](size_t at) {
			return (static_cast<size_t>(single[at]) << 24) | (static_cast<size_t>(single[at + 1]) << 16) |
			       (static_cast<size_t>(single[at + 2]) << 8) | static_cast<size_t>(single[at + 3]);
		};
		auto set_total_length = [](std::vector<uint8_t> &message) {
			for (int b = 0; b < 8; b++) {
				message[8 + b] = static_cast<uint8_t>(static_cast<uint64_t>(message.size()) >> (8 * (7 - b)));
			}
		};
		const size_t s4 = FindSection(single, 4);
		const size_t s6 = FindSection(single, 6);
		const size_t s7 = FindSection(single, 7);
		// 5, 7, 6, 7: a data section before the bitmap section it belongs after
		std::vector<uint8_t> reordered(single.begin(), single.begin() + s6);
		reordered.insert(reordered.end(), single.begin() + s7, single.end() - 4);
		reordered.insert(reordered.end(), single.begin() + s6, single.begin() + s6 + section_length(s6));
		reordered.insert(reordered.end(), single.begin() + s7, single.end() - 4);
		reordered.insert(reordered.end(), {'7', '7', '7', '7'});
		set_total_length(reordered);
		std::string error;
		Check(!Accepted(reordered, error), "a message with its data section before its bitmap section was accepted");
		Check(error.find("out of order") != std::string::npos, "unhelpful error for out-of-order sections: " + error);
		// A product definition section after the data section
		std::vector<uint8_t> trailing(single.begin(), single.end() - 4);
		trailing.insert(trailing.end(), single.begin() + s4, single.begin() + s4 + section_length(s4));
		trailing.insert(trailing.end(), {'7', '7', '7', '7'});
		set_total_length(trailing);
		error.clear();
		Check(!Accepted(trailing, error), "a message with a section after its data section was accepted");
		Check(error.find("after its data section") != std::string::npos,
		      "unhelpful error for a section after the data section: " + error);
		// A description section (here 4) between the data representation and the bitmap, and between the bitmap and
		// the data section. ecCodes cannot read these as one field, so they must not pass the screen
		for (const size_t before : {s6, s7}) {
			std::vector<uint8_t> stray(single.begin(), single.begin() + before);
			stray.insert(stray.end(), single.begin() + s4, single.begin() + s4 + section_length(s4));
			stray.insert(stray.end(), single.begin() + before, single.end());
			set_total_length(stray);
			error.clear();
			Check(!Accepted(stray, error), "a message with section 4 after its data representation was accepted");
			Check(error.find("out of order") != std::string::npos, "unhelpful error for a stray section 4: " + error);
		}
	}
	{ // The sections before the data representation come in the order 1, 2 (optional), 3, 4, 5, each once. ecCodes
	  // accepts a swapped, repeated or missing grid section but then fails or reads the wrong keys.
		const std::vector<uint8_t> single = ReadFile("fixtures/hrrr_msg90_csnow_simple_const.grib2");
		Check(!single.empty() && FindSection(single, 2) == 0, "the single-field source has no local use section");
		CheckAccepted(Assemble(single, {1, 3, 4, 5, 6, 7}), "the standard section order is valid: ");
		CheckRefused(Assemble(single, {1, 4, 3, 5, 6, 7}), "sections 3 and 4 swapped",
		             "section 4 cannot follow section 1");
		CheckRefused(Assemble(single, {1, 3, 3, 4, 5, 6, 7}), "a repeated grid section",
		             "section 3 cannot follow section 3");
		CheckRefused(Assemble(single, {1, 3, 4, 4, 5, 6, 7}), "a repeated product section",
		             "section 4 cannot follow section 4");
		CheckRefused(Assemble(single, {1, 1, 3, 4, 5, 6, 7}), "a repeated identification section",
		             "section 1 cannot follow section 1");
		CheckRefused(Assemble(single, {1, 4, 5, 6, 7}), "a message with no grid section",
		             "section 4 cannot follow section 1");
		CheckRefused(Assemble(single, {1, 3, 5, 6, 7}), "a message with no product section",
		             "section 5 cannot follow section 3");
		CheckRefused(Assemble(single, {3, 4, 5, 6, 7}), "a message that does not start with section 1",
		             "must start with the identification section");
		CheckRefused(Assemble(single, {1, 3, 4, 6, 5, 7}), "a bitmap section before the data representation",
		             "section 6 cannot follow section 4");
		// A local use section (2) between 1 and 3 is allowed once, and nowhere else. The source has none, so borrow a
		// small one by turning a copy of section 3 into section 2.
		std::vector<uint8_t> local = Assemble(single, {1, 3, 3, 4, 5, 6, 7});
		const size_t first3 = FindSection(local, 3);
		local[first3 + 4] = 2;
		CheckAccepted(local, "a local use section between 1 and 3 is valid: ");
		std::vector<uint8_t> two_local = Assemble(single, {1, 3, 3, 3, 4, 5, 6, 7});
		const size_t a = FindSection(two_local, 3);
		two_local[a + 4] = 2;
		two_local[a + ReadBigEndian32(&two_local[a]) + 4] = 2;
		CheckRefused(two_local, "two local use sections", "section 2 cannot follow section 2");
	}
	{ // Only bitmap indicators 0 (explicit bitmap) and 255 (no bitmap) describe a complete single field. 254 (reuse)
	  // and 1-253 (predefined) are ignored by ecCodes, which would then return unmasked values.
		const std::vector<uint8_t> none = ReadFile("fixtures/hrrr_msg90_csnow_simple_const.grib2");
		const std::vector<uint8_t> explicit_bitmap = ReadFile("test/data/masked_gu.grib2");
		Check(!none.empty() && !explicit_bitmap.empty(), "cannot read the bitmap indicator source messages");
		std::string error;
		CheckAccepted(none, "a message with no bitmap (255) was refused: ");
		CheckAccepted(explicit_bitmap, "a message with an explicit bitmap (0) was refused: ");
		for (const int indicator : {1, 100, 253, 254}) {
			std::vector<uint8_t> msg = none;
			msg[FindSection(msg, 6) + 5] = static_cast<uint8_t>(indicator);
			error.clear();
			Check(!Accepted(msg, error), "bitmap indicator " + std::to_string(indicator) + " was accepted");
			Check(error.find("indicator") != std::string::npos,
			      "unhelpful error for bitmap indicator " + std::to_string(indicator) + ": " + error);
		}
		{ // a section 6 with no indicator octet at all
			std::vector<uint8_t> msg = none;
			const size_t section6 = FindSection(msg, 6);
			msg.erase(msg.begin() + section6 + 5);
			Put32(msg, section6, 5);
			for (int b = 0; b < 8; b++) {
				msg[8 + b] = static_cast<uint8_t>(static_cast<uint64_t>(msg.size()) >> (8 * (7 - b)));
			}
			Check(!Accepted(msg, error), "a section 6 without an indicator octet was accepted");
		}
	}
	{ // Without a bitmap (indicator 255) every grid point takes one coded value, so the declared number of values must
	  // equal the number of grid points. Fewer would leave cells unset and more would be read past the grid.
		const std::vector<uint8_t> none = ReadFile("fixtures/hrrr_msg90_csnow_simple_const.grib2");
		Check(!none.empty(), "cannot read the no-bitmap source message");
		const size_t section3 = FindSection(none, 3), section5 = FindSection(none, 5);
		Check(section3 != 0 && section5 != 0 && none[FindSection(none, 6) + 5] == 255, "source message has no bitmap");
		const uint32_t grid_points = ReadBigEndian32(&none[section3 + 6]);
		CheckAccepted(none, "the no-bitmap source message is valid: ");
		Check(ReadBigEndian32(&none[section5 + 5]) == grid_points, "source message declares one value per grid point");
		for (const uint32_t declared : {grid_points - 1, grid_points + 1, uint32_t(0)}) {
			std::vector<uint8_t> msg = none;
			Put32(msg, section5 + 5, declared);
			CheckRefused(msg,
			             "no bitmap with " + std::to_string(declared) + " values for " + std::to_string(grid_points) +
			                 " grid points",
			             "grid has");
		}
		// Changing the grid size instead of the value count breaks the same equality
		std::vector<uint8_t> msg = none;
		Put32(msg, section3 + 6, grid_points + 1);
		CheckRefused(msg, "no bitmap with a grid point count changed to " + std::to_string(grid_points + 1),
		             "grid has");
	}
	{ // With complex packing the group lengths must add up to the declared number of values; fewer would leave the end
	  // of the field unset
		for (const char *path :
		     {"test/data/sample.grib2", "fixtures/nbm_gu_msg.grib2", "fixtures/hrrr_msg70_snod_spatial.grib2"}) {
			const std::vector<uint8_t> valid = ReadFile(path);
			Check(!valid.empty(), std::string("cannot read ") + path);
			const size_t section5 = FindSection(valid, 5);
			std::string error;
			CheckAccepted(valid, std::string(path) + " is valid: ");
			const uint32_t last = ReadBigEndian32(&valid[section5 + 42]); // true length of the last group
			for (const uint32_t other : {last - 1, last + 1}) {
				if (last == 0 && other == last - 1) {
					continue;
				}
				std::vector<uint8_t> msg = valid;
				Put32(msg, section5 + 42, other);
				error.clear();
				Check(!Accepted(msg, error), std::string(path) + ": groups summing to a different count than the " +
				                                 "declared values were accepted (last group " + std::to_string(other) +
				                                 ")");
			}
		}
	}
	std::cout << "checks=" << checks << " messages=" << messages << " failures=" << failures << "\n";
	return failures ? 1 : 0;
}
