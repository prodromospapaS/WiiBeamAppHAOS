#pragma once
#include <string>

// Measures whether this console could convert a disc by itself. Uses made-up data only.
namespace bench {
struct Result { // MB/s
    double decrypt = 0, encrypt = 0, sha1 = 0; // one core
    double convert1 = 0, convert3 = 0;         // every step of a conversion, on one and on all three cores
    double sdWrite = 0, sdRead = 0;
};
// Call inside ui::work. The test file goes to `folder` and is always deleted.
Result run(const std::string &folder);
// Minutes to convert `bytes` with the source and the package both on the SD card, not counting the install.
double minutes(const Result &r, double bytes);
} // namespace bench
