#include "hdr-lut.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <locale>
#include <random>
#include <sstream>

namespace {

using Color = std::array<double, 3>;

constexpr int TABLE_SIZE = 49;
constexpr double REFERENCE_WHITE = 203.0; // cd/m2 of SDR white, ITU-R BT.2408
constexpr double HLG_PEAK = 1000.0;

// SMPTE ST 2084
double pq_encode(double luminance)
{
	const double y = std::pow(std::max(luminance, 0.0) / 10000.0, 0.1593017578125);
	return std::pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);
}

double pq_decode(double value)
{
	const double x = std::pow(std::max(value, 0.0), 1.0 / 78.84375);
	return 10000.0 * std::pow(std::max(x - 0.8359375, 0.0) / (18.8515625 - 18.6875 * x), 1.0 / 0.1593017578125);
}

// ITU-R BT.2100, scene light 0 to 1
double hlg_decode(double value)
{
	return value <= 0.5 ? value * value / 3.0 : (std::exp((value - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
}

// Leaves dark and medium tones alone and rolls off the highlights, ITU-R BT.2390
double compress(double luminance, double peak)
{
	const double range = pq_encode(peak);
	const double target = pq_encode(REFERENCE_WHITE) / range;
	const double value = std::min(pq_encode(luminance) / range, 1.0);
	const double knee = 1.5 * target - 0.5;
	if (value < knee)
		return luminance;
	const double t = (value - knee) / (1.0 - knee), t2 = t * t, t3 = t2 * t;
	const double result = (2.0 * t3 - 3.0 * t2 + 1.0) * knee + (t3 - 2.0 * t2 + t) * (1.0 - knee) +
			      (3.0 * t2 - 2.0 * t3) * target;
	return pq_decode(result * range);
}

Color convert(const Color &code, bool hlg, double peak)
{
	Color light;
	if (hlg) {
		for (int i = 0; i < 3; i++)
			light[i] = hlg_decode(code[i]);
		const double luma = 0.2627 * light[0] + 0.6780 * light[1] + 0.0593 * light[2];
		const double gain = HLG_PEAK * std::pow(luma, 0.2);
		for (double &c : light)
			c *= gain;
	} else {
		for (int i = 0; i < 3; i++)
			light[i] = pq_decode(code[i]);
	}

	// The same factor for all three keeps the hue
	const double brightest = std::max({light[0], light[1], light[2]});
	if (brightest <= 0.0)
		return {0.0, 0.0, 0.0};
	const double gain = compress(brightest, peak) / brightest / REFERENCE_WHITE;
	for (double &c : light)
		c *= gain;

	// BT.2020 to BT.709 primaries
	Color out = {1.660491 * light[0] - 0.587641 * light[1] - 0.072850 * light[2],
		     -0.124550 * light[0] + 1.132900 * light[1] - 0.008349 * light[2],
		     -0.018151 * light[0] - 0.100579 * light[1] + 1.118730 * light[2]};

	// Colors that BT.709 does not have lose saturation, not brightness
	const double luma = std::clamp(0.2126 * out[0] + 0.7152 * out[1] + 0.0722 * out[2], 0.0, 1.0);
	double keep = 1.0;
	for (const double c : out) {
		if (c > 1.0)
			keep = std::min(keep, (1.0 - luma) / (c - luma));
		else if (c < 0.0)
			keep = std::min(keep, luma / (luma - c));
	}
	for (double &c : out)
		c = std::pow(std::clamp(luma + (c - luma) * keep, 0.0, 1.0), 1.0 / 2.4);
	return out;
}

} // namespace

int hdr_lut::table_peak(double max_luminance)
{
	if (!(max_luminance > 0.0))
		return 1000; // Not known, what most films are made for
	return (int)std::lround(std::clamp(max_luminance, 400.0, 10000.0) / 100.0) * 100;
}

std::string hdr_lut::table_path(bool hlg, int peak)
{
	try {
		namespace fs = std::filesystem;
		if (hlg)
			peak = (int)HLG_PEAK;
		const std::string name =
			std::string("obs-mpv-source-v1-") + (hlg ? "hlg-" : "pq-") + std::to_string(peak);
		const fs::path directory = fs::temp_directory_path();
		const fs::path path = directory / (name + ".cube");

		if (!fs::exists(path)) {
			std::ostringstream out;
			out.imbue(std::locale::classic());
			out.precision(6);
			out << std::fixed << "LUT_3D_SIZE " << TABLE_SIZE << '\n';
			const double step = 1.0 / (TABLE_SIZE - 1);
			for (int b = 0; b < TABLE_SIZE; b++) {
				for (int g = 0; g < TABLE_SIZE; g++) {
					for (int r = 0; r < TABLE_SIZE; r++) {
						const Color c = convert({r * step, g * step, b * step}, hlg, peak);
						out << c[0] << ' ' << c[1] << ' ' << c[2] << '\n';
					}
				}
			}

			// Another source can do the same now, so the file has to appear complete
			const fs::path unfinished = directory / (name + "." + std::to_string(std::random_device{}()));
			std::ofstream file(unfinished, std::ios::binary);
			file << out.str();
			file.close();
			std::error_code error;
			if (file)
				fs::rename(unfinished, path, error);
			if (!file || error)
				fs::remove(unfinished, error);
			if (!fs::exists(path))
				return {};
		}
		const auto text = path.u8string();
		return std::string(text.begin(), text.end());
	} catch (const std::exception &) {
		return {};
	}
}
