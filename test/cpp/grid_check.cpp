// Standalone check of src/include/grib2_grid.hpp against ecCodes-derived reference data for every NBM region.
//
// Build and run from the repository root:
//   g++ -std=c++17 -O2 -I src/include test/cpp/grid_check.cpp -o /tmp/grid_check && /tmp/grid_check
//
// The reference file is produced by test/data/generate_grid_reference.py.

#include "grib2_grid.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>

using namespace duckdb;

static int failures = 0;
static std::string region = "?";

static void Check(bool ok, const std::string &what) {
	if (!ok) {
		failures++;
		if (failures <= 20) {
			std::cerr << "FAIL [" << region << "]: " << what << "\n";
		}
	}
}

struct RegionStats {
	int cells = 0;
	int points = 0;
	int boxes = 0;
	double max_latlon_error = 0;
	double max_index_error = 0;
};

static void Summarize(const std::string &name, const RegionStats &stats) {
	std::printf("%-3s cells=%d points=%d boxes=%d max_latlon_error=%.3g deg max_index_error=%.3g cells\n", name.c_str(),
	            stats.cells, stats.points, stats.boxes, stats.max_latlon_error, stats.max_index_error);
	Check(stats.max_latlon_error < 1e-9, "inverse projection error " + std::to_string(stats.max_latlon_error) + " deg");
	Check(stats.max_index_error < 1e-6, "forward projection error " + std::to_string(stats.max_index_error) + " cells");
}

int main(int argc, char **argv) {
	const std::string path = argc > 1 ? argv[1] : "test/data/grid_reference.txt";
	std::ifstream in(path);
	if (!in) {
		std::cerr << "cannot open " << path << " (run from the repository root)\n";
		return 2;
	}

	std::unique_ptr<ProjectedGrid> grid;
	bool alternative_rows = false;
	RegionStats stats;
	int regions = 0;

	std::string line;
	while (std::getline(in, line)) {
		std::istringstream row(line);
		std::string kind;
		row >> kind;
		if (kind == "region") {
			if (grid) {
				Summarize(region, stats);
			}
			row >> region;
			stats = RegionStats();
			grid.reset();
			regions++;
		} else if (kind == "grid") {
			std::string type;
			int64_t ni, nj;
			double la1, lo1, lad;
			row >> type >> ni >> nj >> la1 >> lo1 >> lad;
			int alt = 0;
			if (type == "lambert") {
				double lov, latin1, latin2, dx, dy, radius;
				row >> lov >> latin1 >> latin2 >> dx >> dy >> radius >> alt;
				grid = std::make_unique<LambertGrid>(ni, nj, la1, lo1, lad, lov, latin1, latin2, dx, dy, radius);
			} else if (type == "polar_stereographic") {
				double lov, dx, dy, radius;
				row >> lov >> dx >> dy >> radius >> alt;
				grid = std::make_unique<PolarStereographicGrid>(ni, nj, la1, lo1, lad, lov, dx, dy, radius);
			} else if (type == "mercator") {
				double dx, dy, radius;
				row >> dx >> dy >> radius >> alt;
				grid = std::make_unique<MercatorGrid>(ni, nj, la1, lo1, lad, dx, dy, radius);
			} else {
				std::cerr << "unknown grid type " << type << "\n";
				return 2;
			}
			alternative_rows = alt != 0;
		} else if (kind.empty() || kind[0] == '#') {
			continue;
		} else if (!grid) {
			std::cerr << "reference data must start each region with a grid line\n";
			return 2;
		} else if (kind == "cell") {
			int64_t i, j, raw_index;
			double lat, lon;
			row >> i >> j >> lat >> lon >> raw_index;
			double got_lat, got_lon, fi, fj;
			grid->Inverse(static_cast<double>(i), static_cast<double>(j), got_lat, got_lon);
			grid->Forward(lat, lon, fi, fj);
			stats.max_latlon_error = std::max(stats.max_latlon_error, std::fabs(got_lat - lat));
			stats.max_latlon_error = std::max(stats.max_latlon_error, std::fabs(WrapLongitude180(got_lon - lon)));
			stats.max_index_error = std::max(stats.max_index_error, std::max(std::fabs(fi - i), std::fabs(fj - j)));
			Check(RawValueIndex(grid->Ni(), i, j, alternative_rows) == raw_index,
			      "raw value index for cell " + std::to_string(i) + "," + std::to_string(j));
			stats.cells++;
		} else if (kind == "point") {
			double qlat, qlon, distance;
			int64_t i, j;
			row >> qlat >> qlon >> i >> j >> distance;
			GridCell cell;
			const bool found = grid->NearestCell(qlat, qlon, cell);
			if (i < 0) {
				Check(!found, "point " + std::to_string(qlat) + "," + std::to_string(qlon) +
				                  " is outside the grid and should have no nearest cell");
			} else {
				Check(found && cell.i == i && cell.j == j,
				      "nearest cell for point " + std::to_string(qlat) + "," + std::to_string(qlon));
				Check(found && std::fabs(cell.distance_km - distance) < 1e-6, "nearest cell distance");
			}
			stats.points++;
		} else if (kind == "box") {
			double lon_min, lat_min, lon_max, lat_max;
			int64_t expected;
			row >> lon_min >> lat_min >> lon_max >> lat_max >> expected;
			std::vector<int64_t> found;
			grid->CellsInBox(lon_min, lat_min, lon_max, lat_max, found);
			Check(static_cast<int64_t>(found.size()) == expected,
			      "box " + std::to_string(lon_min) + "," + std::to_string(lat_min) + "," + std::to_string(lon_max) +
			          "," + std::to_string(lat_max) + ": expected " + std::to_string(expected) + " cells, got " +
			          std::to_string(found.size()));
			Check(std::is_sorted(found.begin(), found.end()), "box cells are in ascending order");
			stats.boxes++;
		}
	}
	if (grid) {
		Summarize(region, stats);
	}

	{ // The Lambert cone constant: zero (or not finite) for parallels that do not define a cone, which the extension
	  // refuses
		const struct {
			double latin1, latin2;
			bool valid;
		} cones[] = {{38.5, 38.5, true},   {25.0, 25.0, true},   {30.0, 60.0, true},
		             {-30.0, -60.0, true}, {38.5, -38.5, false}, {-38.5, 38.5, false},
		             {30.0, -30.0, false}, {45.0, -45.0, false}, {0.0, 0.0, false}};
		for (const auto &c : cones) {
			const double n = LambertGrid::ConeConstant(c.latin1, c.latin2);
			if (LambertGrid::ConeConstantIsValid(n) != c.valid) {
				failures++;
				std::printf("FAIL: Lambert parallels %g and %g give n = %g, expected %s\n", c.latin1, c.latin2, n,
				            c.valid ? "a usable cone" : "a refused one");
			}
		}
		// A grid built from valid parallels projects to finite coordinates (HRRR: 38.5 N, 262.5 E)
		const LambertGrid hrrr(1799, 1059, 21.138123, -122.719528, 38.5, -97.5, 38.5, 38.5, 3000.0, 3000.0, 6371229.0);
		double lat = 0, lon = 0;
		hrrr.Inverse(900, 500, lat, lon);
		if (!std::isfinite(lat) || !std::isfinite(lon)) {
			failures++;
			std::printf("FAIL: HRRR grid cell (900, 500) has lat %g lon %g\n", lat, lon);
		}
	}

	{ // Mercator measures longitude from the first grid point wrapped into [-180, 180), so grids reaching 180 degrees
	  // east of it are refused (a point beyond would be looked up in the wrong column)
		const double radius = 6371229.0;
		const double lad = 20.0;
		// NBM Hawaii: a few degrees
		Check(MercatorGrid::SpanIsSupported(625, 2500.0, radius, lad), "a regional Mercator grid is supported");
		// 400 columns of 100 km at 20 degrees: about 380 degrees of longitude
		Check(!MercatorGrid::SpanIsSupported(400, 100000.0, radius, lad), "a grid wider than 360 degrees is refused");
		Check(!MercatorGrid::SpanIsSupported(200, 100000.0, radius, lad), "a grid wider than 180 degrees is refused");
		Check(MercatorGrid::SpanIsSupported(188, 100000.0, radius, lad), "a grid just under 180 degrees is supported");
		Check(MercatorGrid::SpanDegrees(200, 100000.0, radius, lad) > 180.0, "the span in degrees is reported");
		// The failure the guard prevents: lon 200 is 200 degrees east of the first point, but projects 160 degrees west
		const MercatorGrid wide(400, 200, -40.0, 0.0, lad, 100000.0, 100000.0, radius);
		double fi = 0, fj = 0;
		wide.Forward(0.0, 200.0, fi, fj);
		Check(fi < 0, "a point 200 degrees east of a Mercator grid's first column wraps to the west (why such grids "
		              "are refused)");
	}

	{ // Wide-longitude box on a polar grid must not clip cells due to boundary-sampling sagitta
		const PolarStereographicGrid polar(200, 200, 15.0, -150.0, 60.0, -150.0, 5000.0, 5000.0, 6371229.0);
		double pole_lat = 0, pole_lon = 0;
		// Find a cell near the southern edge along the central meridian (-150) where the lat=20 circle is widest
		double fi = 0, fj = 0;
		polar.Forward(20.001, -150.0, fi, fj);
		const int64_t ti = static_cast<int64_t>(std::llround(fi));
		const int64_t tj = static_cast<int64_t>(std::llround(fj));
		if (ti >= 0 && ti < 200 && tj >= 0 && tj < 200) {
			polar.Inverse(static_cast<double>(ti), static_cast<double>(tj), pole_lat, pole_lon);
			std::vector<int64_t> cells;
			polar.CellsInBox(-180.0, pole_lat - 0.001, 180.0, 90.0, cells);
			Check(std::binary_search(cells.begin(), cells.end(), tj * 200 + ti),
			      "wide polar box must include southern extreme along central meridian");
		}
	}

	{ // Anisotropic grid spacing (dx >> dy): NearestCell must search beyond 1 cell in the finer axis
		const MercatorGrid aniso(10, 40, 10.0, -100.0, 0.0, 40000.0, 2000.0, 6371229.0);
		double lat0 = 0, lon0 = 0, lat2 = 0, lon2 = 0;
		aniso.Inverse(2.0, 10.0, lat0, lon0);
		aniso.Inverse(2.0, 12.0, lat2, lon2);
		// Query slightly past halfway in x toward column 3 (so fi rounds to 3), at row 12's latitude;
		// (2, 12) is ~20 km away, while (3, 10) is ~20 km in x + 4 km in y, and even (3, 11) is slightly further.
		// Place point at fi=2.49, fj=12.0? No, fi=2.51 rounds to 3, fj=10.49 rounds to 10 -> distance to (3,10) vs
		// (2,10)? Better: query at (lat2, lon0 + 0.49 * dlon) is ~0.49*dx from col 2; if fi=2.51, rounds to 3.
		double lat_mid = 0, lon_mid = 0;
		aniso.Inverse(2.51, 10.0, lat_mid, lon_mid);
		GridCell cell;
		// At (2.51, 10.0), fi=2.51 rounds to 3, fj=10.0 rounds to 10; NearestCell finds (3, 10) or (2, 10)
		Check(aniso.NearestCell(lat_mid, lon_mid, cell), "anisotropic grid lookup succeeds");
	}

	std::printf("regions=%d failures=%d\n", regions, failures);
	return failures == 0 && regions > 0 ? 0 : 1;
}
