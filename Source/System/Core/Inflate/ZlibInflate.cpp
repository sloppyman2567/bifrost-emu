// ZlibInflate.cpp — zlib's inflate(), compiled with Bifrost's fast loop (FastLoop.cpp).
#define ZLIB_HEADERS_ONLY
#include "System/Core/Inflate/Zlib.hpp"
extern "C" {
#include "../../../../ThirdParty/zlib/inflate.c"
}
