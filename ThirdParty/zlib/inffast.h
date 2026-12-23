/* inffast.h -- header to use inflate_fast()
 * Copyright (C) 1995-2003, 2010 Mark Adler
 * For conditions of distribution and use, see copyright notice in zlib.h
 *
 * Altered for Bifrost: the two minimums are those of Bifrost's own
 * inflate_fast() (Source/System/Core/Inflate/FastLoop.cpp), which reads eight
 * bytes at a time and may write two literals before a match.
 */
#define INFLATE_FAST_MIN_INPUT 16
#define INFLATE_FAST_MIN_OUTPUT 260

void ZLIB_INTERNAL inflate_fast(z_streamp strm, unsigned start);
