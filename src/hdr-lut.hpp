#pragma once

#include <string>

// Lookup tables that turn HDR pictures (PQ or HLG, BT.2020) into SDR (BT.1886, BT.709)
namespace hdr_lut {

// The brightness (cd/m2) that a table is made for, out of what the file says.
// Rounded, so that similar files share a table.
int table_peak(double max_luminance);

// Path of a .cube file for the lut3d filter, written on first use. Empty if that failed.
std::string table_path(bool hlg, int peak);

} // namespace hdr_lut
