#pragma once

//! GRIB2 ecCodes integration helpers for the DuckDB extension.
//!
//! This file contains the low-level helpers used to read and validate GRIB2 message
//! content from ecCodes. It checks that incoming buffers are genuine GRIB payloads,
//! retrieves metadata such as grid definitions and missing-value markers, decodes the
//! grid cell values, and builds the projection geometry needed to map the data back to
//! geographic coordinates. These utilities are intended to be shared by the extension's
//! scalar and table functions that ingest GRIB2 data and expose it as DuckDB values.

// Small helpers around the ecCodes C API shared by the extension's functions.

#include "grib2_grid.hpp"
#include "grib2_message.hpp"
#include "grib2_missing.hpp"
#include "grib2_threading.hpp"

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"

// ecCodes linked through vcpkg
#include <eccodes.h>

#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace duckdb {

struct CodesHandleDeleter {
	void operator()(codes_handle *handle) const {
		if (handle) {
			codes_handle_delete(handle);
		}
	}
};
using CodesHandlePtr = std::unique_ptr<codes_handle, CodesHandleDeleter>;

//! The value of a string key, or nothing when the key is missing
inline optional<std::string> Grib2OptionalString(codes_handle *handle, const char *key) {
	char buffer[256];
	size_t length = sizeof(buffer);
	int rc = codes_get_string(handle, key, buffer, &length);
	if (rc == CODES_SUCCESS) {
		return std::string(buffer);
	}
	if (rc != CODES_BUFFER_TOO_SMALL) {
		return optional<std::string>();
	}
	if (codes_get_length(handle, key, &length) != CODES_SUCCESS || length == 0) {
		return optional<std::string>();
	}
	std::string out(length, '\0');
	if (codes_get_string(handle, key, &out[0], &length) != CODES_SUCCESS) {
		return optional<std::string>();
	}
	// ecCodes writes a null-terminated string and sets length to include the terminator
	const size_t nul = out.find('\0');
	if (nul != std::string::npos) {
		out.resize(nul);
	}
	return out;
}

//! The value of an integer key, or nothing when the key is missing
inline optional<int64_t> Grib2OptionalLong(codes_handle *handle, const char *key) {
	long value = 0;
	if (codes_get_long(handle, key, &value) != CODES_SUCCESS) {
		return optional<int64_t>();
	}
	return static_cast<int64_t>(value);
}

//! The value of a numeric key, or nothing when the key is missing
inline optional<double> Grib2OptionalDouble(codes_handle *handle, const char *key) {
	double value = 0;
	if (codes_get_double(handle, key, &value) != CODES_SUCCESS) {
		return optional<double>();
	}
	return value;
}

inline std::string Grib2KeyAsString(codes_handle *handle, const char *key) {
	return Grib2OptionalString(handle, key).value_or("NA");
}

inline long Grib2LongKey(codes_handle *handle, const char *key, const char *function) {
	long value = 0;
	if (codes_get_long(handle, key, &value) != CODES_SUCCESS) {
		throw InvalidInputException(std::string(function) + ": GRIB key '" + key + "' is missing");
	}
	return value;
}

inline long Grib2LongKeyOrDefault(codes_handle *handle, const char *key, long default_value) {
	return static_cast<long>(Grib2OptionalLong(handle, key).value_or(default_value));
}

inline double Grib2DoubleKey(codes_handle *handle, const char *key, const char *function) {
	double value = 0;
	if (codes_get_double(handle, key, &value) != CODES_SUCCESS) {
		throw InvalidInputException(std::string(function) + ": GRIB key '" + key + "' is missing");
	}
	return value;
}

//! Create an ecCodes handle for the first message in a buffer.
inline CodesHandlePtr OpenGribMessage(const char *function, const char *data, idx_t size) {
	// Cheap pre-check: a GRIB message starts with the 4-byte "GRIB" marker followed by the rest of the indicator
	// section. This also keeps ecCodes from logging errors to stderr for obviously non-GRIB input.
	if (size < 16 || std::memcmp(data, "GRIB", 4) != 0) {
		throw InvalidInputException(std::string(function) + ": input is not a valid GRIB message");
	}
	// Refuse anything the screen cannot vouch for: ecCodes sizes its buffers from the message's own counts and lengths
	std::string screen_error;
	if (!ScreenMessage(reinterpret_cast<const uint8_t *>(data), static_cast<size_t>(size), screen_error)) {
		throw InvalidInputException(std::string(function) + ": " + screen_error);
	}
	// ecCodes gets exactly the first message: the buffer may hold more (a file read into one BLOB), and what was
	// screened must be what ecCodes sees. The screen has already shown the indicator's length fits in `size`.
	MessageSummary indicator;
	size_t needed = 0;
	std::string indicator_error;
	if (ParseIndicator(reinterpret_cast<const uint8_t *>(data), static_cast<size_t>(size), indicator, needed,
	                   indicator_error) != SectionParseResult::OK ||
	    indicator.total_length > static_cast<uint64_t>(size)) {
		throw InvalidInputException(std::string(function) + ": input is not a valid GRIB message");
	}
	// The _copy variant makes ecCodes own its buffer, so the DuckDB vector data can be released safely.
	CodesHandlePtr handle(
	    codes_handle_new_from_message_copy(nullptr, data, static_cast<size_t>(indicator.total_length)));
	if (!handle) {
		throw InvalidInputException(std::string(function) + ": input is not a valid GRIB message");
	}
	return handle;
}

//! Decode every value of the message in ecCodes' "values" order.
inline std::vector<double> DecodeGribValues(codes_handle *handle, const char *function) {
	size_t value_count = 0;
	if (codes_get_size(handle, "values", &value_count) != CODES_SUCCESS) {
		throw InvalidInputException(std::string(function) + ": could not determine the number of values");
	}
	// Checked before the allocation: the count comes from the message
	if (value_count > static_cast<size_t>(MAX_GRID_CELLS)) {
		throw InvalidInputException(std::string(function) + ": the message has " + std::to_string(value_count) +
		                            " values; the limit is " + std::to_string(MAX_GRID_CELLS));
	}
	// Cells with no data must come back as NaN, never as ecCodes' default 9999 (see grib2_missing.hpp). Refuse to
	// decode rather than risk returning that marker as a real value.
	if (!Grib2UseNanForMissing(handle)) {
		throw InvalidInputException(std::string(function) + ": could not set the missing value marker for decoding");
	}
	std::vector<double> values(value_count);
	if (value_count > 0 && codes_get_double_array(handle, "values", values.data(), &value_count) != CODES_SUCCESS) {
		throw InvalidInputException(std::string(function) + ": failed to decode values (unsupported packing?)");
	}
	values.resize(value_count);
	return values;
}

//! The decoded "values" of a message. Cells with no data (masked by a bitmap, or flagged missing by the packing itself)
//! are NaN, see grib2_missing.hpp.
struct DecodedValues {
	//! In ecCodes' stored order, see RawValueIndex()
	std::vector<double> values;

	static bool IsMasked(double value) {
		return Grib2IsMissingValue(value);
	}
	//! The value at a raw index, or nothing for a cell with no data
	optional<double> At(int64_t raw_index) const {
		if (raw_index < 0 || static_cast<size_t>(raw_index) >= values.size()) {
			return optional<double>();
		}
		const double value = values[static_cast<size_t>(raw_index)];
		if (IsMasked(value)) {
			return optional<double>();
		}
		return value;
	}
};

//! Decode a message's values. With expected_cells >= 0 the count must match the grid, which would otherwise let a
//! corrupt message read outside the array.
inline DecodedValues DecodeValues(codes_handle *handle, const char *function, int64_t expected_cells = -1) {
	DecodedValues result;
	result.values = DecodeGribValues(handle, function);
	if (expected_cells >= 0 && static_cast<int64_t>(result.values.size()) != expected_cells) {
		throw InvalidInputException(std::string(function) + ": the message has " +
		                            std::to_string(result.values.size()) + " values but its grid has " +
		                            std::to_string(expected_cells) + " cells");
	}
	return result;
}

//! Everything that defines a grid's geometry. Two messages with equal specs have the same cells, so cell lookups can be
//! reused between them.
struct GridSpec {
	//! ecCodes' gridType: lambert, mercator or polar_stereographic
	std::string type;
	int64_t ni = 0;
	int64_t nj = 0;
	double la1 = 0;
	double lo1 = 0;
	double lad = 0;
	double dx = 0;
	double dy = 0;
	double radius = 0;
	//! Lambert: LoV. Polar stereographic: the orientation of the grid. Unused for Mercator.
	double lov = 0;
	//! Lambert only
	double latin1 = 0;
	double latin2 = 0;
	//! Rows are stored in alternating directions, see RawValueIndex()
	bool alternative_rows = false;

	bool operator==(const GridSpec &other) const {
		return type == other.type && ni == other.ni && nj == other.nj && la1 == other.la1 && lo1 == other.lo1 &&
		       lad == other.lad && dx == other.dx && dy == other.dy && radius == other.radius && lov == other.lov &&
		       latin1 == other.latin1 && latin2 == other.latin2 && alternative_rows == other.alternative_rows;
	}
};

struct Grib2Grid {
	std::unique_ptr<ProjectedGrid> grid;
	GridSpec spec;
};

//! The projection for a spec that MakeGrid has validated
inline std::unique_ptr<ProjectedGrid> BuildGrid(const GridSpec &s) {
	if (s.type == "lambert") {
		return std::make_unique<LambertGrid>(s.ni, s.nj, s.la1, s.lo1, s.lad, s.lov, s.latin1, s.latin2, s.dx, s.dy,
		                                     s.radius);
	}
	if (s.type == "polar_stereographic") {
		return std::make_unique<PolarStereographicGrid>(s.ni, s.nj, s.la1, s.lo1, s.lad, s.lov, s.dx, s.dy, s.radius);
	}
	return std::make_unique<MercatorGrid>(s.ni, s.nj, s.la1, s.lo1, s.lad, s.dx, s.dy, s.radius);
}

//! Build the grid described by a message's grid definition. Throws for grids that are not supported yet. Update
//! docs/SUPPORT.md when the grids, earth shapes or scan orders accepted here change.
inline Grib2Grid MakeGrid(codes_handle *h, const char *function) {
	GridSpec spec;
	spec.type = Grib2KeyAsString(h, "gridType");
	if (spec.type != "lambert" && spec.type != "mercator" && spec.type != "polar_stereographic") {
		throw NotImplementedException(std::string(function) + ": grid type '" + spec.type +
		                              "' is not supported yet (lambert, mercator and polar_stereographic are)");
	}
	// The grid code assumes a spherical earth with the radius ecCodes reports
	const long shape_of_earth = Grib2LongKey(h, "shapeOfTheEarth", function);
	if (shape_of_earth != 0 && shape_of_earth != 1 && shape_of_earth != 6 && shape_of_earth != 8) {
		throw NotImplementedException(std::string(function) + ": shape of the earth " + std::to_string(shape_of_earth) +
		                              " is not supported yet (spherical only)");
	}
	// RawValueIndex() assumes i increases east, j increases north, rows are stored consecutively, and no staggered
	// scanning-mode flags (low 4 bits of Code Table 3.4) are set
	const optional<int64_t> scanning_mode = Grib2OptionalLong(h, "scanningMode");
	if (Grib2LongKey(h, "iScansNegatively", function) != 0 || Grib2LongKey(h, "jScansPositively", function) != 1 ||
	    Grib2LongKey(h, "jPointsAreConsecutive", function) != 0 || (scanning_mode && (*scanning_mode & 0x0F) != 0)) {
		throw NotImplementedException(std::string(function) + ": this scanning mode is not supported yet");
	}

	spec.ni = Grib2LongKey(h, "Ni", function);
	spec.nj = Grib2LongKey(h, "Nj", function);
	spec.la1 = Grib2DoubleKey(h, "latitudeOfFirstGridPointInDegrees", function);
	spec.lo1 = Grib2DoubleKey(h, "longitudeOfFirstGridPointInDegrees", function);
	spec.lad = Grib2DoubleKey(h, "LaDInDegrees", function);
	spec.dx = Grib2DoubleKey(h, "DxInMetres", function);
	spec.dy = Grib2DoubleKey(h, "DyInMetres", function);
	spec.radius = Grib2DoubleKey(h, "radius", function);
	spec.alternative_rows = Grib2LongKeyOrDefault(h, "alternativeRowScanning", 0) != 0;
	// A polar stereographic grid may be true at the pole itself; the cone and cylinder projections cannot
	const double max_lad = spec.type == "polar_stereographic" ? 90.0 : 89.999999;
	// North polar stereographic scales by 1 + sin(LaD), which is zero at LaD = -90 and collapses every cell onto one
	// point
	const bool polar_lad_degenerate = spec.type == "polar_stereographic" && spec.lad <= -89.999999;
	if (!std::isfinite(spec.lad) || std::fabs(spec.lad) > max_lad || polar_lad_degenerate) {
		throw InvalidInputException(std::string(function) + ": the latitude where the grid is true (LaD) is not valid");
	}
	std::string grid_error;
	if (!ValidateGridParameters(spec.ni, spec.nj, spec.la1, spec.lo1, spec.dx, spec.dy, spec.radius, grid_error)) {
		throw InvalidInputException(std::string(function) + ": " + grid_error);
	}

	if (spec.type == "lambert") {
		spec.lov = Grib2DoubleKey(h, "LoVInDegrees", function);
		spec.latin1 = Grib2DoubleKey(h, "Latin1InDegrees", function);
		spec.latin2 = Grib2DoubleKey(h, "Latin2InDegrees", function);
		// Both standard parallels at the equator would make the cone constant zero (a cylinder, not a cone)
		if (!std::isfinite(spec.lov) || !std::isfinite(spec.latin1) || !std::isfinite(spec.latin2) ||
		    std::fabs(spec.latin1) >= 90.0 || std::fabs(spec.latin2) >= 90.0 ||
		    (spec.latin1 == 0.0 && spec.latin2 == 0.0)) {
			throw InvalidInputException(std::string(function) +
			                            ": the Lambert conformal standard parallels or orientation are not valid");
		}
		// Parallels that mirror each other about the equator also give a cone constant of zero
		if (!LambertGrid::ConeConstantIsValid(LambertGrid::ConeConstant(spec.latin1, spec.latin2))) {
			throw InvalidInputException(std::string(function) +
			                            ": the Lambert conformal standard parallels do not define a cone (Latin1 " +
			                            std::to_string(spec.latin1) + ", Latin2 " + std::to_string(spec.latin2) + ")");
		}
		// Dx and Dy are lengths at LaD. The grid is built from them as lengths on the projection plane, which is only
		// right where the projection has scale 1: at a standard parallel. Anywhere else the true spacing differs by the
		// projection's scale factor (ecCodes makes the same assumption), so refuse rather than space the cells wrongly
		if (std::fabs(spec.lad - spec.latin1) > 1e-6 && std::fabs(spec.lad - spec.latin2) > 1e-6) {
			throw NotImplementedException(
			    std::string(function) + ": the Lambert conformal grid length is given at LaD " +
			    std::to_string(spec.lad) + ", which is not a standard parallel (Latin1 " + std::to_string(spec.latin1) +
			    ", Latin2 " + std::to_string(spec.latin2) + "); that is not supported");
		}
	} else if (spec.type == "polar_stereographic") {
		if (Grib2LongKey(h, "southPoleOnProjectionPlane", function) != 0) {
			throw NotImplementedException(std::string(function) + ": south polar stereographic is not supported yet");
		}
		spec.lov = Grib2DoubleKey(h, "orientationOfTheGridInDegrees", function);
		if (!std::isfinite(spec.lov)) {
			throw InvalidInputException(std::string(function) +
			                            ": the polar stereographic grid orientation is not valid");
		}
	} else if (!MercatorGrid::SpanIsSupported(spec.ni, spec.dx, spec.radius, spec.lad)) {
		// The projection measures longitude from the first grid point; a wider grid would look points up in the wrong
		// column
		throw NotImplementedException(
		    std::string(function) + ": a Mercator grid spanning " +
		    std::to_string(MercatorGrid::SpanDegrees(spec.ni, spec.dx, spec.radius, spec.lad)) +
		    " degrees of longitude is not supported yet (the limit is 180)");
	}

	Grib2Grid result;
	result.grid = BuildGrid(spec);
	result.spec = std::move(spec);
	return result;
}

} // namespace duckdb
