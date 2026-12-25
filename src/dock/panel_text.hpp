// Texts for the side panel. Plain C++: no libobs, no Qt.
#pragma once

#include <cstddef>
#include <string>

namespace ntj {
namespace dock {

// Copies the text into a field of fixed size. A text that is too long is cut between two characters, never inside one.
void put(char *dst, size_t n, const std::string &text);

template<size_t N> void put(char (&dst)[N], const std::string &text)
{
	put(dst, N, text);
}

// The panel shows no address and no full path: every "scheme://...", "X:\...", "\\server\..." and "/folder/..." in
// the text becomes "(hidden)". A path can hold spaces, so it takes the rest of the line, up to a character that no
// file name of Windows holds, or up to the ' that closes it.
std::string hide_private(const std::string &text);

} // namespace dock
} // namespace ntj
