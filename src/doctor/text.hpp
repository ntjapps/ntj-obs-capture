// Text helpers of the doctor: cleaning of foreign text, privacy, and short number formats.
// No libobs calls in here.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ntj::doctor {

bool valid_utf8(const std::string &s);

// Text of another DLL, made safe to show: invalid UTF-8 and control characters become spaces, the
// characters < and > become ( and ) (OBS shows labels as rich text), spaces are squeezed and trimmed, and the
// result is cut at a character boundary after at most `max_bytes` bytes.
std::string clean_text(const std::string &in, size_t max_bytes);

// Removes what must not leave this PC, in the window, the report file and the log: addresses (IPv4, IPv6,
// URLs), stream keys and passwords (the word key, password, token and so on followed by = or : and a value,
// and long mixed letter and digit tokens), Wi-Fi names, user and host names after such a word, e-mail
// addresses, and the folders of a user (C:\Users\name\..., /home/name/...).
std::string redact(const std::string &in);

// True for the names of drawing that happens on the processor: Microsoft Basic Render Driver, WARP, llvmpipe and so on.
bool is_software_renderer(const std::string &adapter_name);

// "C:" for C:\Users\x\Videos, "D:" for d:/rec, "/" for a path that starts with a slash, "" for anything else,
// network paths (\\server\share and //server/share) included.
std::string drive_of(const std::string &path);

// 12.3 with `decimals` digits, without a trailing ".0" when decimals is 0.
std::string fmt_number(double v, int decimals);
// "9.8 Mbps", "640 kbps", "0 kbps"
std::string fmt_rate(double kbps);
// "812 MB", "1.5 GB", "2.1 TB" from kilobytes (1 kB = 1000 bytes)
std::string fmt_size(double kb);
// "45 minutes", "3.5 hours", "2 days"
std::string fmt_hours(double hours);
// Percent of the whole processor: "under 1%" below one, else rounded.
std::string fmt_percent(double p);

} // namespace ntj::doctor
