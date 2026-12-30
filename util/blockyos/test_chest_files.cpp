// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors
// Linux or macOS, unprivileged. Compile with c++ -std=c++17 -Isrc.
#include "client/chest_files.h"
#include <cassert>
#include <filesystem>
#include <iostream>

int main()
{
	char temp[] = "/tmp/blockyos-chest-XXXXXX";
	if (!mkdtemp(temp) || setenv("HOME", temp, 1) || chdir(temp))
		return 1;

	chest::Files files;
	std::vector<chest::Entry> entries;
	std::string note = "From the river\n";
	auto ok = [](const std::string &error) {
		if (!error.empty()) {
			std::cerr << error << std::endl;
			exit(1);
		}
	};
	ok(files.create(".", "Plans", nullptr));
	ok(files.create("./Plans", "Trips", nullptr));
	ok(files.create(".", "Draft", &note));

	// The home view does not follow links, escape its root or list private files.
	assert(!symlink("Plans", "Shortcut"));
	assert(!mkdir(".hidden", 0700));
	assert(!files.create("./Shortcut", "Unwanted", nullptr).empty());
	assert(!files.create(".", "../escape", &note).empty());
	assert(!files.create(".", ".hidden", &note).empty());
	assert(!files.list("..", entries).empty());
	ok(files.list(".", entries));
	assert(entries.size() == 2 && entries[0].name == "Plans" && entries[1].name == "Draft");

	// No silent replacement on create, rename or move.
	auto original = entries[1];
	std::string other = "Different";
	assert(!files.create(".", "Draft", &other).empty());
	ok(files.create("./Plans", "Existing", &other));
	assert(!files.move(".", original, "./Plans", "Existing").empty());
	ok(files.move(".", original, "./Plans/Trips", "Plan.txt"));
	ok(files.list("./Plans/Trips", entries));
	assert(entries.size() == 1 && entries[0].name == "Plan.txt");
	std::string data;
	ok(files.readFile("./Plans/Trips", entries[0], data, 2048));
	assert(data == note);

	// An app can replace the selected entry between selection and submission.
	ok(files.create(".", "Draft", &other));
	assert(!files.move(".", original, ".", "Wrong").empty());
	assert(!files.readFile(".", original, data, 2048).empty());
	ok(files.list("./Plans", entries));
	ok(files.readFile("./Plans", entries[1], data, 2048));
	assert(data == other);
	std::filesystem::remove_all(temp);
	std::cout << "PASS local chest file operations\n";
}
