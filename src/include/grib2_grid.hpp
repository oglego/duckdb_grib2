#pragma once

//! Geometry helpers for GRIB2 grids.
//!
//! This file provides the projected-grid geometry and lookup logic used by the extension to reason about GRIB2
//! data in geographic space. ecCodes decodes the message and exposes the raw values and metadata, but it does not
//! provide the extension's desired spatial abstraction: validated grid geometry, cell indexing for alternate row
//! scanning, nearest-cell lookup, and bounding-box selection in lat/lon coordinates. This layer fills that gap.
//!
//! Deliberately free of DuckDB and ecCodes dependencies so they can be unit tested on their own
//! (see test/cpp/grid_check.cpp).
//!
//! Every grid NBM publishes is regular in the plane of a map projection: Lambert conformal (CONUS), polar
//! stereographic (Alaska) and Mercator (Hawaii, Puerto Rico, Guam). ProjectedGrid implements nearest-cell and
//! box selection once; each projection supplies only its forward and inverse math.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace duckdb {

//! Largest grid (ni * nj) accepted. A decoded message is held in memory as doubles and ecCodes works on a second copy
//! while unpacking, so this bounds the decode of a single message at about 1 GiB (16 bytes a cell). That memory is not
//! counted against DuckDB's memory_limit. It also keeps ni * nj well inside int64 arithmetic. For scale: NBM CONUS is
//! 3.7 million cells, HRRR 1.9 million, ECMWF 0.1 degree global 6.5 million, MRMS CONUS 24.5 million.
constexpr int64_t MAX_GRID_CELLS = 64000000;

//! Check the numbers read from a message's grid definition before building a grid from them. A corrupt or hostile
//! message could otherwise give zero or negative spacing (division by zero), NaN, or a huge grid.
//! Returns false and sets `error` when a value is not usable.
inline bool ValidateGridParameters(int64_t ni, int64_t nj, double la1_deg, double lo1_deg, double dx_m, double dy_m,
                                   double radius_m, std::string &error) {
	if (ni < 1 || nj < 1) {
		error = "the grid has no cells (Ni = " + std::to_string(ni) + ", Nj = " + std::to_string(nj) + ")";
		return false;
	}
	if (ni > MAX_GRID_CELLS / nj) {
		error = "the grid is too large (" + std::to_string(ni) + " x " + std::to_string(nj) + " cells; the limit is " +
		        std::to_string(MAX_GRID_CELLS) + ")";
		return false;
	}
	if (!std::isfinite(la1_deg) || la1_deg < -90.0 || la1_deg > 90.0 || !std::isfinite(lo1_deg)) {
		error = "the first grid point is not a valid latitude and longitude";
		return false;
	}
	if (!std::isfinite(dx_m) || !std::isfinite(dy_m) || dx_m <= 0.0 || dy_m <= 0.0) {
		error = "the grid spacing must be a positive number of metres";
		return false;
	}
	if (!std::isfinite(radius_m) || radius_m <= 0.0) {
		error = "the earth radius must be a positive number of metres";
		return false;
	}
	return true;
}

struct GridCell {
	int64_t i;
	int64_t j;
	double lat;
	double lon;
	double distance_km;
};

//! Wrap a longitude in degrees into [-180, 180). Accepts both the 0..360 and -180..180 conventions.
inline double WrapLongitude180(double lon) {
	return lon - 360.0 * std::floor((lon + 180.0) / 360.0);
}

//! Index into ecCodes' "values" array for the cell (i, j), where i increases east and j increases north.
//!
//! With alternative row scanning (scanning mode flag bit 4) adjacent rows are stored in opposite directions, and
//! ecCodes returns "values" in that stored order while latitudes and longitudes are in canonical order. Pairing
//! values[k] with lat/lon[k] would silently mirror every other row. Assumes iScansNegatively = 0,
//! jScansPositively = 1 and jPointsAreConsecutive = 0; callers must reject other scanning modes.
inline int64_t RawValueIndex(int64_t ni, int64_t i, int64_t j, bool alternative_row_scanning) {
	const bool reversed_row = alternative_row_scanning && (j & 1) != 0;
	return j * ni + (reversed_row ? ni - 1 - i : i);
}

//! A grid of ni x nj cells, regular in the plane of a map projection. Cell (i, j) is stored row-major with i
//! increasing east and j increasing north; cell (0, 0) is the first grid point. All projections assume a spherical
//! earth, which is what NBM uses.
class ProjectedGrid {
public:
	virtual ~ProjectedGrid() = default;

	int64_t Ni() const {
		return ni;
	}
	int64_t Nj() const {
		return nj;
	}

	//! Fractional grid coordinates (fi, fj) of a lat/lon point. Cell centres are at integer coordinates.
	void Forward(double lat_deg, double lon_deg, double &fi, double &fj) const {
		double x;
		double y;
		Project(lat_deg, lon_deg, x, y);
		fi = (x - x1) / dx;
		fj = (y - y1) / dy;
	}

	//! Latitude and longitude (longitude in -180..180) of the centre of cell (i, j).
	void Inverse(double i, double j, double &lat_deg, double &lon_deg) const {
		Unproject(x1 + i * dx, y1 + j * dy, lat_deg, lon_deg);
	}

	//! Nearest cell to a lat/lon point. Returns false when the point lies outside the grid footprint.
	bool NearestCell(double lat_deg, double lon_deg, GridCell &out) const {
		double fi;
		double fj;
		Forward(lat_deg, lon_deg, fi, fj);
		if (!std::isfinite(fi) || !std::isfinite(fj) || fi < -0.5 || fj < -0.5 || fi > ni - 0.5 || fj > nj - 0.5) {
			return false;
		}
		const int64_t ci = static_cast<int64_t>(std::floor(fi + 0.5));
		const int64_t cj = static_cast<int64_t>(std::floor(fj + 0.5));
		bool found = false;
		// The grid is regular in projected space, so the nearest cell on the sphere is the rounded cell or one of
		// its neighbours (wider along the finer axis when grid spacing is strongly anisotropic).
		const int64_t radius_i = dx < dy * 0.75 ? std::min<int64_t>(16, static_cast<int64_t>(std::ceil(dy / dx))) : 1;
		const int64_t radius_j = dy < dx * 0.75 ? std::min<int64_t>(16, static_cast<int64_t>(std::ceil(dx / dy))) : 1;
		for (int64_t dj = -radius_j; dj <= radius_j; dj++) {
			for (int64_t di = -radius_i; di <= radius_i; di++) {
				const int64_t i = ci + di;
				const int64_t j = cj + dj;
				if (i < 0 || j < 0 || i >= ni || j >= nj) {
					continue;
				}
				double cell_lat;
				double cell_lon;
				Inverse(static_cast<double>(i), static_cast<double>(j), cell_lat, cell_lon);
				const double distance = HaversineKm(lat_deg, lon_deg, cell_lat, cell_lon);
				if (!found || distance < out.distance_km) {
					out = GridCell {i, j, cell_lat, cell_lon, distance};
					found = true;
				}
			}
		}
		return found;
	}

	//! Appends the flat index (j * ni + i) of every cell whose centre lies inside the lat/lon box, in ascending order.
	//! Longitudes may use either convention, and each may be written with any multiple of 360 added. The box runs east
	//! from lon_min to lon_max, so lon_max < lon_min (modulo 360) crosses the antimeridian, and a box 360 degrees or
	//! more wide covers every longitude.
	void CellsInBox(double lon_min, double lat_min, double lon_max, double lat_max, std::vector<int64_t> &out) const {
		// Width of the box in degrees east, computed before wrapping so both longitude conventions work
		double span = lon_max - lon_min;
		if (span >= 360.0) {
			span = 360.0;
		} else {
			// Eastward distance modulo 360. Endpoints a full turn apart can leave a span below -360 (for example
			// [300, -150]), so adding 360 once is not enough.
			span -= 360.0 * std::floor(span / 360.0);
		}
		lon_min = WrapLongitude180(lon_min);

		// Project the box outline. The image of a simply connected region is bounded by the image of its boundary, so
		// the outline gives the grid window to scan. Keep the step at most ~1 degree so wide boxes at large radii do
		// not sag inward past the 2-cell padding.
		const int samples = std::max<int>(64, static_cast<int>(std::ceil(span)) + 1);
		double min_fi = INFINITY;
		double max_fi = -INFINITY;
		double min_fj = INFINITY;
		double max_fj = -INFINITY;
		bool finite = true;
		for (int s = 0; s < samples; s++) {
			const double t = static_cast<double>(s) / (samples - 1);
			const double lon = lon_min + span * t;
			const double lat = lat_min + (lat_max - lat_min) * t;
			const double edge_lat[4] = {lat_min, lat, lat_max, lat};
			const double edge_lon[4] = {lon, lon_min + span, lon, lon_min};
			for (int e = 0; e < 4; e++) {
				double fi;
				double fj;
				Forward(edge_lat[e], edge_lon[e], fi, fj);
				if (!std::isfinite(fi) || !std::isfinite(fj)) {
					finite = false;
					continue;
				}
				min_fi = std::min(min_fi, fi);
				max_fi = std::max(max_fi, fi);
				min_fj = std::min(min_fj, fj);
				max_fj = std::max(max_fj, fj);
			}
		}
		int64_t i0 = 0;
		int64_t i1 = ni - 1;
		int64_t j0 = 0;
		int64_t j1 = nj - 1;
		if (finite) {
			i0 = std::max<int64_t>(static_cast<int64_t>(std::floor(min_fi)) - 2, 0);
			i1 = std::min<int64_t>(static_cast<int64_t>(std::ceil(max_fi)) + 2, ni - 1);
			j0 = std::max<int64_t>(static_cast<int64_t>(std::floor(min_fj)) - 2, 0);
			j1 = std::min<int64_t>(static_cast<int64_t>(std::ceil(max_fj)) + 2, nj - 1);
		}
		for (int64_t j = j0; j <= j1; j++) {
			for (int64_t i = i0; i <= i1; i++) {
				double lat;
				double lon;
				Inverse(static_cast<double>(i), static_cast<double>(j), lat, lon);
				const double east_of_min = WrapLongitude180(lon - lon_min - 180.0) + 180.0;
				if (lat >= lat_min && lat <= lat_max && east_of_min <= span) {
					out.push_back(j * ni + i);
				}
			}
		}
	}

protected:
	static constexpr double PI = 3.14159265358979323846;
	static constexpr double DEG = PI / 180.0;

	ProjectedGrid(int64_t ni_p, int64_t nj_p, double dx_m, double dy_m, double radius_m)
	    : ni(ni_p), nj(nj_p), dx(dx_m), dy(dy_m), radius(radius_m) {
	}

	//! Project a lat/lon point to metres in the projection plane.
	virtual void Project(double lat_deg, double lon_deg, double &x, double &y) const = 0;
	//! Inverse of Project. Returns longitude in -180..180.
	virtual void Unproject(double x, double y, double &lat_deg, double &lon_deg) const = 0;

	//! Derived constructors call this last, once their projection parameters are set.
	void SetOrigin(double la1_deg, double lo1_deg) {
		Project(la1_deg, lo1_deg, x1, y1);
	}

	//! Keep the poles away from the singularities of the projections
	static double ClampLatitude(double lat_deg) {
		return std::max(-89.999999, std::min(89.999999, lat_deg));
	}

	int64_t ni;
	int64_t nj;
	double dx;
	double dy;
	double radius;

private:
	double HaversineKm(double lat1, double lon1, double lat2, double lon2) const {
		const double p1 = lat1 * DEG;
		const double p2 = lat2 * DEG;
		const double dl = (lon2 - lon1) * DEG;
		const double a = std::sin((p2 - p1) / 2) * std::sin((p2 - p1) / 2) +
		                 std::cos(p1) * std::cos(p2) * std::sin(dl / 2) * std::sin(dl / 2);
		const double clamped_a = std::max(0.0, std::min(1.0, a));
		return 2 * (radius / 1000.0) * std::asin(std::sqrt(clamped_a));
	}

	double x1 = 0;
	double y1 = 0;
};

//! Lambert conformal conic (GRIB2 grid template 3.30). Used for CONUS.
class LambertGrid final : public ProjectedGrid {
public:
	//! The cone constant n for standard parallels latin1 and latin2 (degrees). It is zero when the parallels mirror
	//! each other about the equator (for example 30 and -30) or both lie on it: that is a cylinder, not a cone, and the
	//! projection formulas divide by n.
	static double ConeConstant(double latin1_deg, double latin2_deg) {
		const double p1 = latin1_deg * DEG;
		const double p2 = latin2_deg * DEG;
		if (std::fabs(p1 - p2) < 1e-12) {
			return std::sin(p1);
		}
		return std::log(std::cos(p1) / std::cos(p2)) / std::log(std::tan(PI / 4 + p2 / 2) / std::tan(PI / 4 + p1 / 2));
	}

	//! Whether a cone constant can be projected with: finite and clearly away from zero. Real grids sit far from the
	//! limit (CONUS has n of about 0.62, polar grids approach 1).
	static bool ConeConstantIsValid(double n) {
		return std::isfinite(n) && std::fabs(n) >= 1e-6;
	}

	LambertGrid(int64_t ni_p, int64_t nj_p, double la1_deg, double lo1_deg, double lad_deg, double lov_deg,
	            double latin1_deg, double latin2_deg, double dx_m, double dy_m, double radius_m)
	    : ProjectedGrid(ni_p, nj_p, dx_m, dy_m, radius_m), lov(lov_deg) {
		const double p1 = latin1_deg * DEG;
		const double p0 = lad_deg * DEG;
		n = ConeConstant(latin1_deg, latin2_deg);
		f = std::cos(p1) * std::pow(std::tan(PI / 4 + p1 / 2), n) / n;
		rho0 = radius * f / std::pow(std::tan(PI / 4 + p0 / 2), n);
		SetOrigin(la1_deg, lo1_deg);
	}

protected:
	void Project(double lat_deg, double lon_deg, double &x, double &y) const override {
		const double phi = ClampLatitude(lat_deg) * DEG;
		const double rho = radius * f / std::pow(std::tan(PI / 4 + phi / 2), n);
		const double theta = n * WrapLongitude180(lon_deg - lov) * DEG;
		x = rho * std::sin(theta);
		y = rho0 - rho * std::cos(theta);
	}

	void Unproject(double x, double y, double &lat_deg, double &lon_deg) const override {
		const double sign = n < 0 ? -1.0 : 1.0;
		const double dy_rho = rho0 - y;
		const double rho = sign * std::hypot(x, dy_rho);
		const double theta = std::atan2(sign * x, sign * dy_rho);
		lat_deg = (2 * std::atan(std::pow(radius * f / rho, 1.0 / n)) - PI / 2) / DEG;
		lon_deg = WrapLongitude180(lov + theta / n / DEG);
	}

private:
	double lov;
	double n = 0;
	double f = 0;
	double rho0 = 0;
};

//! North polar stereographic (GRIB2 grid template 3.20), true at latitude lad, with lov the longitude pointing
//! down the map. Used for Alaska. South polar grids are not supported.
class PolarStereographicGrid final : public ProjectedGrid {
public:
	PolarStereographicGrid(int64_t ni_p, int64_t nj_p, double la1_deg, double lo1_deg, double lad_deg, double lov_deg,
	                       double dx_m, double dy_m, double radius_m)
	    : ProjectedGrid(ni_p, nj_p, dx_m, dy_m, radius_m), lov(lov_deg),
	      scale(radius_m * (1.0 + std::sin(lad_deg * DEG))) {
		SetOrigin(la1_deg, lo1_deg);
	}

protected:
	void Project(double lat_deg, double lon_deg, double &x, double &y) const override {
		const double rho = scale * std::tan(PI / 4 - ClampLatitude(lat_deg) * DEG / 2);
		const double theta = WrapLongitude180(lon_deg - lov) * DEG;
		x = rho * std::sin(theta);
		y = -rho * std::cos(theta);
	}

	void Unproject(double x, double y, double &lat_deg, double &lon_deg) const override {
		const double rho = std::hypot(x, y);
		lat_deg = (PI / 2 - 2 * std::atan(rho / scale)) / DEG;
		lon_deg = WrapLongitude180(lov + std::atan2(x, -y) / DEG);
	}

private:
	double lov;
	double scale;
};

//! Mercator (GRIB2 grid template 3.10) with grid spacing true at latitude lad. Used for Hawaii, Puerto Rico and
//! Guam. The grid orientation angle is not used: ecCodes reports a non-zero value for these grids, but ignoring it
//! reproduces ecCodes' coordinates to about 1e-13 degrees.
class MercatorGrid final : public ProjectedGrid {
public:
	//! Whether every column lies less than half a turn of longitude east of the first grid point. Project() measures
	//! longitude from that point wrapped into [-180, 180), so a point further east than that lands on the far side of
	//! the grid and would be looked up in the wrong column (or reported as outside the grid). Real regional Mercator
	//! grids (NBM Hawaii, Puerto Rico, Guam) span a few degrees; a global one cannot be handled by this class.
	static bool SpanIsSupported(int64_t ni, double dx_m, double radius_m, double lad_deg) {
		const double scale = radius_m * std::cos(lad_deg * DEG);
		if (!std::isfinite(scale) || scale <= 0.0) {
			return false;
		}
		return static_cast<double>(ni - 1) * dx_m / scale < PI;
	}

	//! Longitude covered by the grid's columns, in degrees, for error messages
	static double SpanDegrees(int64_t ni, double dx_m, double radius_m, double lad_deg) {
		return static_cast<double>(ni - 1) * dx_m / (radius_m * std::cos(lad_deg * DEG)) / DEG;
	}

	MercatorGrid(int64_t ni_p, int64_t nj_p, double la1_deg, double lo1_deg, double lad_deg, double dx_m, double dy_m,
	             double radius_m)
	    : ProjectedGrid(ni_p, nj_p, dx_m, dy_m, radius_m), lon0(lo1_deg), scale(radius_m * std::cos(lad_deg * DEG)) {
		SetOrigin(la1_deg, lo1_deg);
	}

protected:
	void Project(double lat_deg, double lon_deg, double &x, double &y) const override {
		x = scale * WrapLongitude180(lon_deg - lon0) * DEG;
		y = scale * std::log(std::tan(PI / 4 + ClampLatitude(lat_deg) * DEG / 2));
	}

	void Unproject(double x, double y, double &lat_deg, double &lon_deg) const override {
		lat_deg = (2 * std::atan(std::exp(y / scale)) - PI / 2) / DEG;
		lon_deg = WrapLongitude180(lon0 + x / scale / DEG);
	}

private:
	double lon0;
	double scale;
};

} // namespace duckdb
