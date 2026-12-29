// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "Reader.hpp"
#include "nhcd_structs.h"
#include <algorithm>
#include <cerrno>
#include <cstring>

// Each map returns physical block numbers in host order. Hole is reserved
// by that format and cannot be the number of an allocated block.
template<uint16_t Hole, typename BlockMap>
static uint32_t readMapped(const Reader &reader, RefFile *file, uint32_t blockSize,
	BlockMap map, void *ptr, uint32_t start, uint32_t count)
{
	if (start > reader.lba_len() || count > reader.lba_len() - start ||
	    count > SIZE_MAX / LBA_SIZE) {
		errno = EIO;
		return 0;
	}

	uint8_t *out = static_cast<uint8_t*>(ptr);
	const uint32_t end = start + count;
	while (start < end) {
		const uint32_t block = start / blockSize;
		const uint32_t offset = start % blockSize;
		const uint32_t physical = map(block);
		const uint32_t remaining = end - start;
		uint32_t span = std::min(remaining, blockSize - offset);
		// Merge only adjacent holes or physically consecutive data blocks.
		for (uint32_t i = 1; span < remaining; ++i) {
			const uint32_t next = map(block + i);
			if (next != (physical == Hole ? Hole : physical + i)) {
				break;
			}
			span += std::min(remaining - span, blockSize);
		}

		const size_t bytes = static_cast<size_t>(span) * LBA_SIZE;
		if (physical == Hole) {
			memset(out, 0, bytes);
		} else {
			const off64_t lba = reader.lba_start() + static_cast<off64_t>(physical) * blockSize + offset;
			errno = 0;
			if (file->seekoAndRead(LBA_TO_BYTES(lba), SEEK_SET, out, LBA_SIZE, span) != span) {
				if (!errno) {
					errno = EIO;
				}
				return 0;
			}
		}
		out += bytes;
		start += span;
	}
	return count;
}
