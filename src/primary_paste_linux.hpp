#pragma once

#if defined(__linux__)

namespace primary_paste {

// Whether a middle click pastes the primary selection here, as this desktop's
// own terminals have it. On GNOME that's its gtk-enable-primary-paste
// setting, off by default since GNOME 50; everywhere else it's yes.
//
// On GNOME this asks the desktop portal each time, so a change to the setting
// applies at once. That takes about a millisecond; never more than a second.
bool enabled();

} // namespace primary_paste

#endif
