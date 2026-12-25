// Writes files and says the truth about it. No libobs: the unit tests run without OBS.
//
// OBS's own os_quick_write_utf8_file and obs_data_save_json_safe are not used in this plugin: they do not look at the results of
// fflush and fclose. On a full disk a file of less than about 4 KB fails only there, so an empty file would be called a success
// and even take the place of a good one. Here every byte goes straight to the system (WriteFile, write: no buffer of a C runtime
// in between, so there is nothing to flush), and the results of the writes and of the close count.
//
// What is written is with the system, not yet on the disk: a crash of OBS loses nothing of it, a power cut or a crash of the
// system can. The disk is not waited for (no fsync, no FlushFileBuffers), because that can take seconds while cameras record,
// and the settings are saved on the thread of OBS's window.
#pragma once

#include <cstddef>
#include <string>

namespace ntjc {

class OutFile {
public:
	OutFile() = default;
	~OutFile() { close(); }
	OutFile(const OutFile &) = delete;
	OutFile &operator=(const OutFile &) = delete;

	// Never overwrites: false if the file exists (then `exists` is true) or cannot be made.
	bool open_new(const std::string &path, bool &exists);
	// Empties the file if it exists.
	bool open_over(const std::string &path);
	bool write(const char *data, size_t size);
	// False when the system reports only now that something was not written (a network drive does).
	bool close();
	bool is_open() const;

private:
	bool open(const std::string &path, bool only_new, bool &exists);
#ifdef _WIN32
	void *h_ = nullptr; // a HANDLE; null = closed
#else
	int fd_ = -1;
#endif
};

// Makes a new file with this content. False if it exists (then `exists` is true, and it is not touched) or if not every byte was
// accepted; no part of a file stays behind then.
bool write_new_file(const std::string &path, const std::string &content, bool &exists);

// Puts this content in the place of the file. It is written to `path`.tmp first and takes the place only when every byte was
// accepted: after a failure the file is as it was. With `keep_backup` the file before it becomes `path`.bak; a write that fails (a
// full disk) does not touch the older .bak either.
bool replace_file(const std::string &path, const std::string &content, bool keep_backup);

} // namespace ntjc
