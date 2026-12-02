#ifndef __SOUND_H__
#define __SOUND_H__


// Fire-and-forget sound effects through XAudio2. PCM WAV files are loaded once, then played any number of
// times at once, each with its own volume and pitch. Without an audio device everything silently does nothing.
class CSound
{
public:
	typedef int SoundId;
	static const SoundId INVALID_SOUND = -1;

	static void Init();
	static void Terminate();

	// Paths go through FileSystem ("Data/Sounds/hit.wav"); loading the same path twice returns the same id.
	static SoundId Load(const char* pPath);

	// pitch scales the playback rate: 2 is an octave up and twice as short.
	static void Play(SoundId sound, float volume = 1.f, float pitch = 1.f);

private:

	static void ReleaseFinishedVoices();
};

#endif
