#ifndef RUNNER_SCREEN_HOST_CHANNEL_H_
#define RUNNER_SCREEN_HOST_CHANNEL_H_

#include <flutter_linux/flutter_linux.h>
#include <gtk/gtk.h>

#include <string>
#include <vector>

// The Hook App's screen host (native/screen-host-linux): started with the
// window, stopped with it, reached from Dart over
// `net.potafree.shinphony.hook/screen-host` like the macOS and Windows
// runners: setEnabled(bool) and refresh, each answered with the host's
// status map (the status.json schema). requestScreenRecording and
// requestAccessibility both open the desktop portal's dialog for the one
// combined grant (screen and input); they answer once the user has chosen,
// with the status, or an error when the grant was not given.
typedef struct _ScreenHostChannel ScreenHostChannel;

// The Hook state folder: an absolute --state-dir argument (the CLI passes
// its own when it starts the app for a phone), else an absolute
// SHINPHONY_HOOK_STATE_DIR, else ~/.shinphony-agent.
std::string screen_host_state_dir(char** arguments);

// Starts the host on state_dir (none when empty or unusable: every call
// then answers host-unavailable) and answers the channel on messenger.
// window is the parent of the portal's dialog.
ScreenHostChannel* screen_host_channel_new(FlBinaryMessenger* messenger, GtkWindow* window,
                                           const std::string& state_dir);
void screen_host_channel_free(ScreenHostChannel* channel);

#endif  // RUNNER_SCREEN_HOST_CHANNEL_H_
