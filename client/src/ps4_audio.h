#ifndef PS4_AUDIO_H
#define PS4_AUDIO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Modulo audio puro: nessuna dipendenza SCE/Discord.
 * Tutti i buffer sono forniti dal chiamante; nessuna allocazione. */

typedef struct { int16_t last; int started; } ps4_resampler_t;

void ps4_resampler_init(ps4_resampler_t *r);

/* 256 campioni mono 16 kHz -> 768 mono 48 kHz.
 * Per ogni campione cur emette il segmento prev->cur ai punti
 * 0, 1/3, 2/3 (il punto 3/3 e' il primo campione del segmento
 * successivo): la rampa resta continua anche al confine tra blocchi,
 * al prezzo di un ritardo di un campione di ingresso. Al primo blocco
 * prev = in256[0], quindi i primi tre campioni valgono in256[0].
 * Interpolazione con arrotondamento al piu' vicino, simmetrico. */
void ps4_resample_16k_to_48k(ps4_resampler_t *r, const int16_t *in256, int16_t *out768);

/* Clamp a [-32768, 32767]. */
int16_t ps4_clip_i32(int32_t v);

/* dst_stereo[i] += src_stereo[i] * gain_q8 / 256 (256 = 1.0),
 * per frames frame stereo (2*frames valori). Arrotondamento al piu'
 * vicino simmetrico; accumulo saturato a int32. frames <= 0: no-op. */
void ps4_mix_add_i32(int32_t *dst_stereo, const int16_t *src_stereo, int frames, int gain_q8);

#define PS4_MIX_RING_FRAMES 48000

/* Anello di mix stereo a 48 kHz (1 secondo), timeline assoluta in frame.
 * Attenzione alle dimensioni (~384 KiB): allocare statico/heap, non sullo stack. */
typedef struct {
  int32_t buf[PS4_MIX_RING_FRAMES * 2];
  uint64_t read_pos;
  int started;
  uint64_t underrun_grains, late_drops, resyncs;
} ps4_mix_ring_t;

void ps4_mix_ring_init(ps4_mix_ring_t *ring);

/* Somma frames frame stereo alla posizione assoluta pos della timeline,
 * con wrap modulo PS4_MIX_RING_FRAMES. Ritorna 0, oppure -1 se il blocco
 * e' interamente nel passato (pos+frames <= read_pos: conta late_drops)
 * o se gli argomenti non sono validi.
 * Semantiche aggiuntive (pensate per timestamp assoluti arbitrari):
 * - prima push in assoluto: read_pos viene sincronizzata a pos
 *   (started), senza contare un resync;
 * - blocco parzialmente in ritardo (pos < read_pos < pos+frames):
 *   la parte gia' passata viene scartata e il resto sommato, ritorno 0;
 * - pos almeno un anello intero avanti a read_pos: discontinuita',
 *   buffer azzerato, read_pos = pos, conta resyncs;
 * - coda oltre read_pos+PS4_MIX_RING_FRAMES: scartata, per non
 *   sovrascrivere (aliasing modulo) audio non ancora letto. */
int ps4_mix_ring_push_at(ps4_mix_ring_t *ring, uint64_t pos, const int16_t *src_stereo, int frames);

/* Legge 256 frame stereo clippati da read_pos, azzera la regione letta
 * e avanza read_pos di 256. Ritorna il numero di frame non-silenzio
 * (almeno un canale != 0); se sono tutti silenzio conta underrun_grains.
 * Una read prima di qualsiasi push parte da read_pos = 0 e conta
 * underrun se vuota. out NULL: ritorno 0 senza avanzare. */
int ps4_mix_ring_read_grain(ps4_mix_ring_t *ring, int16_t *out_stereo_256);

/* peak = max |in[i]| (|-32768| = 32768); rms_x10 = round(10 * RMS).
 * n <= 0 o in NULL: uscite azzerate. Puntatori di uscita NULL ignorati. */
void ps4_pcm_stats(const int16_t *in, int n, int *peak_out, int *rms_x10_out);

/* Mic cleanup (48 kHz mono): high-pass ~150 Hz, noise gate with
 * hangover/fade, 0.75 gain + soft clip. Hardware 0.4.1: silence
 * RMS 4-58, speech RMS 400+, peaks clipping at 32767. */
typedef struct {
  int32_t hp_prev_in;
  int32_t hp_prev_out; /* Q8 */
  int gate_gain_q8;    /* 0..256 */
  int hangover_frames;
} ps4_mic_proc_t;
void ps4_mic_proc_init(ps4_mic_proc_t *p);
/* Process n samples in place; returns post-HP RMS (pre-gate). */
int ps4_mic_proc_frame(ps4_mic_proc_t *p, int16_t *frame, int n);

#ifdef __cplusplus
}
#endif

#endif /* PS4_AUDIO_H */
