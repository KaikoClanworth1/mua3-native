// Takes personal details out of the text files that go with an online report (launcher/ports.h): the Windows account's
// names, the PC's name, user folders in paths, e-mail and IP addresses, and other players' names from LAN play.
#pragma once
#include <string>
#include <vector>

namespace privacy {

// This PC's names, as they can appear in a log: the account, the profile folder, the player's full name, the PC.
std::vector<std::string> LocalNames();
std::string Redact(const std::string& text, const std::vector<std::string>& names);

} // namespace privacy
