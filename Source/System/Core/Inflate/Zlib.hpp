// Zlib.hpp — the declarations of ThirdParty/zlib, each function with the prefix z_. zlib's internal headers have no include
// guards: a file that includes one of zlib's .c files includes this one with ZLIB_HEADERS_ONLY set.
#pragma once
#ifndef Z_PREFIX
#define Z_PREFIX
#endif
#ifndef ZLIB_CONST
#define ZLIB_CONST
#endif
#ifndef HAVE_HIDDEN
#define HAVE_HIDDEN
#endif
#include "../../../../ThirdParty/zlib/zutil.h"
#ifndef ZLIB_HEADERS_ONLY
extern "C" {
#include "../../../../ThirdParty/zlib/inftrees.h"
#include "../../../../ThirdParty/zlib/inflate.h"
#include "../../../../ThirdParty/zlib/inffast.h"
}
#endif
