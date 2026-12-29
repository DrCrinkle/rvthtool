/***************************************************************************
 * RVT-H Tool                                                              *
 * verify.h: Verify a bank in an RVT-H disk image.                         *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#pragma once

#include "tcharx.h"

#ifdef __cplusplus
#include "librvth/rvth.hpp"
#include <cstdlib>

struct VerifyResult {
	unsigned long long total_errors;
	int exit_code;
};

// A failed scan takes precedence over any mismatches counted before it stopped.
inline VerifyResult verify_result(int status, const RvtH::WiiErrorCount_t &counts)
{
	unsigned long long total = 0;
	for (unsigned int count : counts.errs) {
		total += count;
	}
	return {total, status != 0 ? EXIT_FAILURE : (total != 0 ? 2 : EXIT_SUCCESS)};
}

extern "C" {
#endif

/**
 * 'verify' command.
 * @param rvth_filename	RVT-H device or disk image filename.
 * @param s_bank	Bank number (as a string). (If NULL, assumes bank 1.)
 * @return 0 if clean, 2 for completed scans with mismatches, 1 on failure.
 */
int verify(const TCHAR *rvth_filename, const TCHAR *s_bank);

#ifdef __cplusplus
}
#endif
