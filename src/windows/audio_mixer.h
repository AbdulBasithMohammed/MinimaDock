#pragma once
#include <windows.h>
#include <memory>
#include <string>
#include <vector>

namespace minima {
// Posted to the notify window when a new mixer snapshot is ready (after a
// refresh request, or when an app opens a new audio session).
inline constexpr UINT mixer_changed_message=WM_APP+34;
// One row of the volume mixer: every audio session of one program on the
// default playback device (Brave's tabs share one row, as in Windows' mixer).
struct MixerApp {
    std::wstring key;   // Executable path, or "system" for system sounds.
    std::wstring name;  // File description, else the session's name, else the exe name.
    float level=1;      // ISimpleAudioVolume scalar of the first session.
    bool muted=false;   // Every session of the program is muted.
    bool active=false;  // At least one session is playing now.
    bool system=false;  // Windows' system sounds session.
};
// Per-app volume of the default playback device (Core Audio session volumes).
// All COM work runs on a background MTA thread; the GUI only reads snapshots
// and queues changes, so it never waits on the audio service.
class AudioMixer {
public:
    AudioMixer();
    ~AudioMixer();
    AudioMixer(const AudioMixer&)=delete;
    AudioMixer& operator=(const AudioMixer&)=delete;
    void start(HWND notify);
    void stop();
    // Re-reads the sessions (and the default device); posts mixer_changed_message.
    void refresh();
    std::vector<MixerApp> snapshot() const;
    std::wstring device_name() const;
    // Newest value per app wins; older pending ones are dropped.
    void set_level(const std::wstring& key,float value);
    void set_muted(const std::wstring& key,bool value);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
