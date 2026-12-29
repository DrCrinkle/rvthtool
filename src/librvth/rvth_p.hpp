/***************************************************************************
 * RVT-H Tool (librvth)                                                    *
 * rvth_p.cpp: RVT-H image handler. (PRIVATE CLASS)                        *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#pragma once

#include "rvth.hpp"
#include "RefFile.hpp"

// Enums
#include "rvth_enums.h"
#include "nhcd_structs.h"

// C++ STL classes
#include <atomic>
#include <memory>
#include <vector>

class RvtH;
class RvtHPrivate
{
public:
	explicit RvtHPrivate(RvtH *q);
	~RvtHPrivate();

private:
	RvtH *const q_ptr;
	std::atomic_flag writing = ATOMIC_FLAG_INIT;
	DISABLE_COPY(RvtHPrivate)

public:
	/** General utility functions **/

	/**
	 * Check if a block is empty.
	 * @param block Block
	 * @param size Block size (Must be a multiple of 64 bytes.)
	 * @return True if the block is all zeroes; false if not.
	 */
	static bool isBlockEmpty(const uint8_t *block, unsigned int size);

	/**
	 * Find the next run of adjacent non-empty blocks in a buffer.
	 *
	 * Used to coalesce sparse writes: instead of writing each non-empty
	 * block individually, adjacent non-empty blocks are written as a single
	 * run. Empty blocks are skipped, so the destination file stays sparse.
	 *
	 * Iterate by passing (*pRunStart + *pRunSize) back in as `pos`.
	 *
	 * @param buf		[in] Buffer
	 * @param buf_size	[in] Size of buf, in bytes. (Must be a multiple of block_size.)
	 * @param block_size	[in] Block size, in bytes. (Must be a multiple of 64 bytes.)
	 * @param pos		[in] Offset to start searching at, in bytes.
	 * @param pRunStart	[out] Offset of the start of the run, in bytes.
	 * @param pRunSize	[out] Size of the run, in bytes.
	 * @return True if a run was found; false if there are no more runs.
	 */
	static bool findNextSparseRun(const uint8_t *buf, unsigned int buf_size,
		unsigned int block_size, unsigned int pos,
		unsigned int *pRunStart, unsigned int *pRunSize);

public:
	/** Constructor functions **/

	/**
	 * Open a Wii or GameCube disc image.
	 * @param f_img	[in] RefFile
	 * @return Error code. (If negative, POSIX error; otherwise, see RvtH_Errors.)
	 */
	int openGcm(const RefFilePtr &f_img);

	/**
	 * Check for MBR and/or GPT.
	 * @param f_img	[in] RefFile*
	 * @param pMBR	[out] True if the HDD has an MBR.
	 * @param pGPT	[out] True if the HDD has a GPT.
	 * @return Error code. (If negative, POSIX error; otherwise, see RvtH_Errors.)
	 */
	static int checkMBR(RefFile *f_img, bool *pMBR, bool *pGPT);

	/**
	 * Open an RVT-H disk image.
	 * @param f_img	[in] RefFile*
	 * @return Error code. (If negative, POSIX error; otherwise, see RvtH_Errors.)
	 */
	int openHDD(const RefFilePtr &f_img);

public:
	/** Accessors **/

	/**
	 * Get the number of banks in the RVT-H disk image.
	 * @return Number of banks.
	 */
	inline unsigned int bankCount(void) const
	{
		return static_cast<unsigned int>(entries.size());
	}

	/**
	 * Is this RVT-H object an RVT-H Reader / HDD image, or a standalone disc image?
	 * @param rvth RVT-H object
	 * @return True if the RVT-H object is an RVT-H Reader / HDD image; false if it's a standalone disc image.
	 */
	inline bool isHDD(void) const
	{
		switch (imageType) {
			case RVTH_ImageType_HDD_Reader:
			case RVTH_ImageType_HDD_Image:
				return true;

			default:
				break;
		}

		return false;
	}

public:
	// Callback reentry is possible even on a single thread. Never block a
	// nested writer waiting for the very callback it is running inside.
	class WriteClaim {
		RvtHPrivate *owner;
		DISABLE_COPY(WriteClaim)
	public:
		explicit WriteClaim(RvtHPrivate *p) : owner(p->writing.test_and_set() ? nullptr : p) {}
		~WriteClaim() { if (owner) owner->writing.clear(); }
		explicit operator bool() const { return owner != nullptr; }
	};

	/** Private functions **/

	/**
	 * Make the RVT-H object writable.
	 * @return Error code. (If negative, POSIX error; otherwise, see RvtH_Errors.)
	 */
	int makeWritable(void);

	/**
	 * Write a bank table entry to disk.
	 * @param bank		[in] Bank number. (0-7)
	 * @param pTimestamp	[out,opt] Timestamp written to the bank entry.
	 * @return Error code. (If negative, POSIX error; otherwise, see RvtH_Errors.)
	 */
	int writeBankEntry(unsigned int bank, time_t *pTimestamp = nullptr,
		const RvtH_BankEntry *pending = nullptr);

	// A null iosForce requests raw copy without import post-processing.
	int importBank(RvtH *source, unsigned int bank_dest, unsigned int bank_src,
		RvtH_Progress_Callback callback, void *userdata, const int *iosForce);
	bool reservedByPrevious(unsigned int bank) const {
		return bank > 0 && !(bank == 1 && bankCount() > 8) &&
			entries[bank-1].extent_unknown;
	}

public:
	/** Recryption functions (recrypt.cpp) **/

	int recryptID(unsigned int bank);

public:
	// Reference-counted FILE*
	RefFilePtr file;

	// NHCD bank table header
	// NOTE: This will be nullptr for e.g. GCM disc images.
	std::unique_ptr<NHCD_BankTable_Header> nhcdHeader;

	// BankEntry objects
	// - RVT-H system or disk image: 8 (usually)
	// - Standalone disc image: 1
	std::vector<RvtH_BankEntry> entries;

	// Image type
	RvtH_ImageType_e imageType;

	// NHCD header status
	NHCD_Status_e nhcdStatus;
};
