#ifndef VN_PLAYER_ES_H
#define VN_PLAYER_ES_H

/* Vita playback of HLS / MPEG-TS: packets from the MediaSrc go straight to the
 * hardware H.264 decoder (SceAvcdec) and the AAC / MP3 decoder (SceAudiodec);
 * picture and sound are kept in step by the audio clock. Used by player.c when
 * the stream isn't an MP4 that SceAvPlayer can take. */
#include "media.h"
#include <SDL.h>
#include <stdint.h>

/* Takes ownership of ms. 0 ok, else a reason in err. */
int es_start(MediaSrc *ms, char *err, size_t errlen);
/* Call before SDL initializes so it cannot consume all CDRAM needed by the decoder. */
void es_reserve_vram(void);
/* Once per frame. Returns 0 playing, 1 ended, -1 failed (reason in err). */
int es_update(int boost_pct, char *err, size_t errlen);
SDL_Texture *es_texture(int *w, int *h);   /* NULL until the first picture */
void es_stop(void);

void es_audio_delay(int ms);
int es_stats(char lines[3][96]);
int es_has_frame(void);
uint64_t es_pos_ms(void);
uint64_t es_dur_ms(void);
void es_pause(int paused);
void es_seek_ms(uint64_t ms);
int es_refilling(void);
int es_waiting(void);
float es_buffered(void);
int es_audio_count(void);
const char *es_audio_language(int i);
const char *es_audio_label(int i);
int es_audio_current(void);
void es_audio_select(int i);
int es_quality_count(void);
int es_quality_current(void);
int es_quality_label(int i, char *out, size_t outlen);
int es_quality_select(int i);
void es_track_label_fn(void (*fn)(char *out, size_t n, int idx, const char *code, int channels));

#endif
