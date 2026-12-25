// What a player's log needs to say about the phone itself, so a report can tell a crash from the system closing the
// app for memory, and a slow renderer from a phone that has turned its clocks down for heat.
#pragma once

namespace android {

// A fatal signal in our own code or a driver's (not one the Android runtime handles itself) leaves one line in
// mua3.log and logcat (the signal, the thread, the library and offset it happened in) before Android's own crash
// reporter takes over. Call once, after the log file is open.
void InstallCrashLog();

// Every ten seconds, one line: the system's thermal status, each CPU cluster's clock and the limit the system
// allows it now, this app's memory and what the phone has left.
void StartDeviceStatus();

} // namespace android
