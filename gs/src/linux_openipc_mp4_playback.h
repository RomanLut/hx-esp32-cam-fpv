#pragma once

class IMp4PlaybackBackend;

// Plays the MP4 files that this GS recorded in the OpenIPC modes, for LinuxPlaybackManager::setMp4Backend().
IMp4PlaybackBackend& getLinuxMp4Playback();
