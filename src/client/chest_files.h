// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

// Linux-only local operations. Paths and selections are produced by the
// native browser, never from node metadata, inventory fields or Lua.
namespace chest {
struct Entry {
	std::string name;
	struct stat info;
	bool folder() const { return S_ISDIR(info.st_mode); }
};

inline bool validName(const std::string &s)
{
	return !s.empty() && s.front() != '.' && s.find('/') == std::string::npos &&
			std::none_of(s.begin(), s.end(), [](unsigned char c) {
				return c < 32 || c == 127;
			});
}

class Fd {
public:
	explicit Fd(int fd) : value(fd) {}
	Fd(const Fd &) = delete;
	Fd &operator=(const Fd &) = delete;
	~Fd() { if (value >= 0) close(value); }
	int value;
};

class Files {
	Fd home;
	static int openHome()
	{
		const char *path = getenv("HOME");
		if (!path || *path != '/' || geteuid() == 0)
			return -1;
		return open(path, O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW | O_RDONLY);
	}

	int resolve(const std::string &path, bool folder) const
	{
		struct open_how how{};
		how.flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | (folder ? O_DIRECTORY : 0);
		how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV;
		return syscall(SYS_openat2, home.value, path.c_str(), &how, sizeof(how));
	}

	static bool matches(const Entry &entry, const struct stat &now)
	{
		return entry.info.st_dev == now.st_dev && entry.info.st_ino == now.st_ino &&
				entry.info.st_ctim.tv_sec == now.st_ctim.tv_sec &&
				entry.info.st_ctim.tv_nsec == now.st_ctim.tv_nsec;
	}

public:
	Files() : home(openHome()) {}

	// Empty result means success. Return Linux errors to the player.
	std::string list(const std::string &path, std::vector<Entry> &entries) const
	{
		entries.clear();
		int fd = resolve(path, true);
		if (fd < 0)
			return strerror(errno);
		std::unique_ptr<DIR, int(*)(DIR*)> dir(fdopendir(fd), closedir);
		if (!dir) {
			std::string error = strerror(errno);
			close(fd);
			return error;
		}
		while (true) {
			errno = 0;
			auto *item = readdir(dir.get());
			if (!item) {
				if (errno)
					return strerror(errno);
				break;
			}
			struct stat info;
			if (validName(item->d_name) &&
					!fstatat(fd, item->d_name, &info, AT_SYMLINK_NOFOLLOW) &&
					(S_ISREG(info.st_mode) || S_ISDIR(info.st_mode)))
				entries.push_back({item->d_name, info});
		}
		std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
			return a.folder() != b.folder() ? a.folder() : a.name < b.name;
		});
		return {};
	}

	std::string readFile(const std::string &path, const Entry &entry,
			std::string &data, size_t limit) const
	{
		Fd file(resolve(path + "/" + entry.name, false));
		if (file.value < 0)
			return strerror(errno);
		struct stat info;
		if (fstat(file.value, &info) || !S_ISREG(info.st_mode) || !matches(entry, info))
			return "File changed. Refresh first.";
		data.clear();
		char buf[8192];
		while (data.size() < limit) {
			ssize_t n = read(file.value, buf, std::min(sizeof(buf), limit - data.size()));
			if (n < 0)
				return strerror(errno);
			if (!n)
				break;
			data.append(buf, n);
		}
		return {};
	}

	std::string create(const std::string &path, const std::string &name,
			const std::string *text) const
	{
		if (!validName(name))
			return "Use a visible name without slashes.";
		Fd dir(resolve(path, true));
		if (dir.value < 0)
			return strerror(errno);
		if (!text)
			return mkdirat(dir.value, name.c_str(), 0700) ? strerror(errno) : "";

		// O_EXCL also works on the live guest's overlay filesystem.
		Fd file(openat(dir.value, name.c_str(),
				O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600));
		if (file.value < 0)
			return strerror(errno);
		size_t offset = 0;
		while (offset < text->size()) {
			ssize_t n = write(file.value, text->data() + offset, text->size() - offset);
			if (n <= 0)
				return "Incomplete file. Check free space.";
			offset += n;
		}
		if (fsync(file.value))
			return "Could not sync file. Check storage.";
		return {};
	}

	std::string move(const std::string &from, const Entry &entry,
			const std::string &to, const std::string &name) const
	{
		if (!validName(name))
			return "Use a visible name without slashes.";
		Fd src(resolve(from, true));
		if (src.value < 0)
			return strerror(errno);
		Fd dst(resolve(to, true));
		if (dst.value < 0)
			return strerror(errno);
		struct stat info;
		if (fstatat(src.value, entry.name.c_str(), &info, AT_SYMLINK_NOFOLLOW) ||
				!matches(entry, info))
			return "Selection changed. Refresh first.";
		if (renameat2(src.value, entry.name.c_str(), dst.value, name.c_str(), RENAME_NOREPLACE))
			return strerror(errno);
		return {};
	}
};
} // namespace chest
