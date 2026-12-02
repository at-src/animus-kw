/* The mixed output the host plays: 44.1 kHz stereo floats. */
#ifndef ANIMUS_AUDIO_H
#define ANIMUS_AUDIO_H

#define AUDIO_RATE 44100

/* Implemented by each host. Called from the mixer thread with interleaved stereo samples. */
void host_audio_write(const float *stereo, int frames);
/* Frames the host can take right now without falling behind (used to pace the mixer). */
int host_audio_room(void);

#endif
