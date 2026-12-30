// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#ifdef __linux__
#include <linux/openat2.h>
#include <sys/syscall.h>
#endif

// Local file operations. Paths and selections are produced by the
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
#ifdef __APPLE__
		if (path.front() == '/' || ("/" + path + "/").find("/../") != std::string::npos) {
			errno = EXDEV;
			return -1;
		}
		return openat(home.value, path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK |
				O_NOFOLLOW_ANY | (folder ? O_DIRECTORY : 0));
#else
		struct open_how how{};
		how.flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | (folder ? O_DIRECTORY : 0);
		how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV;
		return syscall(SYS_openat2, home.value, path.c_str(), &how, sizeof(how));
#endif
	}

	static std::string taken()
	{
		return errno == EEXIST ? "That name is already used here." : strerror(errno);
	}

public:
	static bool matches(const Entry &entry, const struct stat &now)
	{
#ifdef __APPLE__
		const auto &a = entry.info.st_ctimespec, &b = now.st_ctimespec;
#else
		const auto &a = entry.info.st_ctim, &b = now.st_ctim;
#endif
		return entry.info.st_dev == now.st_dev && entry.info.st_ino == now.st_ino &&
				a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
	}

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
			return "This file changed. Select it again.";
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
			return "Names can't start with a dot or contain a slash.";
		Fd dir(resolve(path, true));
		if (dir.value < 0)
			return strerror(errno);
		if (!text)
			return mkdirat(dir.value, name.c_str(), 0700) ? taken() : "";

		// O_EXCL also works on the live guest's overlay filesystem.
		Fd file(openat(dir.value, name.c_str(),
				O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600));
		if (file.value < 0)
			return taken();
		size_t offset = 0;
		while (offset < text->size()) {
			ssize_t n = write(file.value, text->data() + offset, text->size() - offset);
			if (n <= 0)
				return "The file is incomplete. Check free space.";
			offset += n;
		}
		if (fsync(file.value))
			return "The file may not be saved. Check storage.";
		return {};
	}

	std::string move(const std::string &from, const Entry &entry,
			const std::string &to, const std::string &name) const
	{
		if (!validName(name))
			return "Names can't start with a dot or contain a slash.";
		Fd src(resolve(from, true));
		if (src.value < 0)
			return strerror(errno);
		Fd dst(resolve(to, true));
		if (dst.value < 0)
			return strerror(errno);
		struct stat info;
		if (fstatat(src.value, entry.name.c_str(), &info, AT_SYMLINK_NOFOLLOW) ||
				!matches(entry, info))
			return "This item changed. Select it again.";
#ifdef __APPLE__
		const int failed = renameatx_np(src.value, entry.name.c_str(), dst.value,
				name.c_str(), RENAME_EXCL);
#else
		const int failed = renameat2(src.value, entry.name.c_str(), dst.value,
				name.c_str(), RENAME_NOREPLACE);
#endif
		if (failed)
			return taken();
		return {};
	}
};
} // namespace chest
