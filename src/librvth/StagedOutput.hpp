// SPDX-License-Identifier: GPL-2.0-or-later
// Same-directory publication of regular files. The writer owns its open
// handles and must check and close them before calling commit().
#pragma once

#include "tcharx.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#ifdef _WIN32
# include <windows.h>
# include <atomic>
# include <direct.h>
# include <fcntl.h>
# include <io.h>
# include <sys/stat.h>
#else
# include <sys/stat.h>
# include <unistd.h>
#endif

class StagedOutput
{
public:
	StagedOutput() = default;
	StagedOutput(const StagedOutput &) = delete;
	StagedOutput &operator=(const StagedOutput &) = delete;
	~StagedOutput()
	{
		if (m_stream) fclose(m_stream);
		if (!m_temp.empty()) {
			FileId id;
			if (identify(m_temp.c_str(), id) == 0 && id == m_staged) {
				_tremove(m_temp.c_str());
			}
		}
	}

	// A null source denotes an in-place update or an unnamed input.
	int begin(const TCHAR *source, const TCHAR *destination)
	{
		if (!destination || !*destination || !m_temp.empty()) return -EINVAL;
		int ret = identify(destination, m_original);
		if (ret != 0) return ret;
		// Replacing a directory entry must not bypass a read-only output.
#ifdef _WIN32
		if (m_original.exists && _taccess(destination, 2) != 0) return error();
#else
		if (m_original.exists && access(destination, W_OK) != 0) return error();
#endif
		if (m_original.exists && source) {
			FileId input;
			ret = identify(source, input, true);
			if (ret != 0) return ret;
			if (input == m_original) return -EINVAL;
		}
		m_dest = destination;
		return reserve();
	}

	const TCHAR *path() const { return m_temp.c_str(); }

	// Transfer the exclusively created wb+ stream once; never reopen by path.
	FILE *releaseStream()
	{
		FILE *stream = m_stream;
		m_stream = nullptr;
		return stream;
	}

	int commit() { return commitSet(this, 1); }

	// Check buffered and deferred write errors, including those on close.
	static int finish(FILE *fp)
	{
		int ret = ferror(fp) ? -EIO : 0;
		if (fflush(fp) != 0) ret = error();
#ifdef _WIN32
		if (!ret && _commit(_fileno(fp)) != 0) ret = error();
#else
		if (!ret && fsync(fileno(fp)) != 0) ret = error();
#endif
		if (fclose(fp) != 0 && !ret) ret = error();
		return ret;
	}

	// Cooperating writers use the same first file. The lock covers the
	// generation check and replacements, not the (possibly long) writes.
	// Each rename is atomic, not the set. A crash can leave backups and
	// the lock directory for manual recovery.
	static int commitSet(StagedOutput *files, size_t count)
	{
		if (!files || !count || files[0].m_temp.empty()) return -EINVAL;
		const std::tstring lock = files[0].m_dest + _T(".rvth-lock");
#ifdef _WIN32
		if (_tmkdir(lock.c_str()) != 0) return error();
#else
		if (mkdir(lock.c_str(), 0700) != 0) return error();
#endif
		const int ret = commitLocked(files, count);
#ifdef _WIN32
		const int removed = _trmdir(lock.c_str());
#else
		const int removed = rmdir(lock.c_str());
#endif
		if (removed != 0) {
			_ftprintf(stderr, _T("Unable to remove publication lock '%s'.\n"), lock.c_str());
		}
		return ret;
	}

private:
	struct FileId {
		bool exists = false;
#ifdef _WIN32
		DWORD volume = 0, high = 0, low = 0;
#else
		dev_t volume = 0;
		ino_t inode = 0;
#endif
		bool operator==(const FileId &other) const
		{
			return exists == other.exists && volume == other.volume &&
#ifdef _WIN32
				high == other.high && low == other.low;
#else
				inode == other.inode;
#endif
		}
	};
	FILE *m_stream = nullptr;
	FileId m_original, m_staged;
	std::tstring m_dest, m_temp;

	static int error() { return errno ? -errno : -EIO; }

	static int identify(const TCHAR *path, FileId &id, bool source = false)
	{
		id = FileId{};
#ifdef _WIN32
		const DWORD attrs = GetFileAttributes(path);
		if (attrs == INVALID_FILE_ATTRIBUTES) {
			return (!source && GetLastError() == ERROR_FILE_NOT_FOUND) ? 0 : -EACCES;
		}
		if (!source && (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE |
		                        FILE_ATTRIBUTE_REPARSE_POINT))) return -EINVAL;
		HANDLE h = CreateFile(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h == INVALID_HANDLE_VALUE) return -EACCES;
		BY_HANDLE_FILE_INFORMATION info;
		const bool ok = GetFileType(h) == FILE_TYPE_DISK && GetFileInformationByHandle(h, &info);
		CloseHandle(h);
		if (!ok) return -EIO;
		id.volume = info.dwVolumeSerialNumber;
		id.high = info.nFileIndexHigh;
		id.low = info.nFileIndexLow;
#else
		struct stat st;
		if ((source ? stat(path, &st) : lstat(path, &st)) != 0) {
			return (!source && errno == ENOENT) ? 0 : error();
		}
		if (!source && !S_ISREG(st.st_mode)) return -EINVAL;
		id.volume = st.st_dev;
		id.inode = st.st_ino;
#endif
		id.exists = true;
		return 0;
	}

	int reserve()
	{
#ifdef _WIN32
		static std::atomic<unsigned long> serial{0};
		std::tstring tmp;
		int fd = -1;
		for (int i = 0; i < 100; ++i) {
			TCHAR suffix[48];
			_sntprintf(suffix, 48, _T(".rvth-%lu-%lu"), GetCurrentProcessId(), ++serial);
			tmp = m_dest + suffix;
			fd = _topen(tmp.c_str(), _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_NOINHERIT,
			            _S_IREAD | _S_IWRITE);
			if (fd >= 0 || errno != EEXIST) break;
		}
		if (fd < 0) return error();
		BY_HANDLE_FILE_INFORMATION info;
		if (GetFileInformationByHandle(reinterpret_cast<HANDLE>(_get_osfhandle(fd)), &info)) {
			m_staged.volume = info.dwVolumeSerialNumber;
			m_staged.high = info.nFileIndexHigh;
			m_staged.low = info.nFileIndexLow;
			m_stream = _tfdopen(fd, _T("wb+"));
		}
#else
		std::string tmp = m_dest + ".rvth-XXXXXX";
		const int fd = mkstemp(&tmp[0]);
		if (fd < 0) return error();
		struct stat st;
		if (fstat(fd, &st) == 0) {
			m_staged.volume = st.st_dev;
			m_staged.inode = st.st_ino;
			m_stream = fdopen(fd, "wb+");
		}
#endif
		if (!m_stream) {
			const int ret = error();
#ifdef _WIN32
			_close(fd);
#else
			close(fd);
#endif
			_tremove(tmp.c_str());
			return ret;
		}
		m_staged.exists = true;
		m_temp.swap(tmp);
		return 0;
	}

	int unchanged() const
	{
		if (m_temp.empty() || m_stream) return -EINVAL;
		FileId current;
		const int ret = identify(m_dest.c_str(), current);
		return ret ? ret : (current == m_original ? 0 : -EBUSY);
	}

	static int replace(const TCHAR *from, const TCHAR *to)
	{
#ifdef _WIN32
		return MoveFileEx(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : -EIO;
#else
		return rename(from, to) == 0 ? 0 : error();
#endif
	}

	int publish()
	{
		FileId current;
		int ret = identify(path(), current);
		if (ret != 0) return ret;
		if (!(current == m_staged)) return -EBUSY;
		ret = replace(path(), m_dest.c_str());
		if (ret == 0) m_temp.clear();
		return ret;
	}

	static int commitLocked(StagedOutput *files, size_t count)
	{
		// One replacement needs no backup and never removes the old name first.
		if (count == 1) {
			const int ret = files[0].unchanged();
			return ret ? ret : files[0].publish();
		}
		std::vector<StagedOutput> backups(count);
		for (size_t i = 0; i < count; ++i) {
			const int ret = files[i].unchanged();
			if (ret != 0) return ret;
			for (size_t j = 0; j < i; ++j) {
				if (files[i].m_dest == files[j].m_dest || (files[i].m_original.exists &&
				    files[i].m_original == files[j].m_original)) return -EINVAL;
			}
			if (files[i].m_original.exists) {
				const int err = backups[i].begin(nullptr, files[i].m_dest.c_str());
				if (err != 0) return err;
				if (fclose(backups[i].releaseStream()) != 0) return error();
			}
		}

		// Save the original inode rather than copying its contents. On
		// filesystems without hard links this also works for large files.
		int ret = 0;
		size_t touched = 0;
		while (touched < count) {
			StagedOutput &file = files[touched];
			StagedOutput &backup = backups[touched];
			ret = file.unchanged();
			if (ret != 0) break;
			if (file.m_original.exists) {
				ret = replace(file.m_dest.c_str(), backup.path());
				if (ret != 0) break;
				backup.m_staged = file.m_original;
			}
			++touched;
			ret = file.publish();
			if (ret != 0) break;
		}
		if (!ret) return 0;

		while (touched > 0) {
			--touched;
			StagedOutput &file = files[touched];
			StagedOutput &backup = backups[touched];
			// A non-cooperating writer may have taken the name. Never
			// overwrite its file or delete our only recovery copy.
			FileId current;
			const bool ours = identify(file.m_dest.c_str(), current) == 0 &&
				(!current.exists || current == file.m_staged);
			if (file.m_original.exists) {
				if (!ours || backup.publish() != 0) {
					_ftprintf(stderr, _T("Restore '%s' from '%s'.\n"), file.m_dest.c_str(), backup.path());
					backup.m_temp.clear();
				}
			} else if (file.m_temp.empty() && (!ours || (current.exists && _tremove(file.m_dest.c_str()) != 0))) {
				_ftprintf(stderr, _T("Unable to roll back '%s'.\n"), file.m_dest.c_str());
			}
		}
		return ret;
	}
};
