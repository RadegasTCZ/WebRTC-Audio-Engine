/* Copyright (c) 2026 RadegasTCZ. Local file of WebRTC Audio Engine (not upstream); BSD-3-Clause, see COPYING. */
/* RNNoise with two inputs: it listens to one signal and processes another. Plus its 960-point inverse transform.
   Nothing here allocates, except rnn_detect_init (freed again before it returns). */
#ifndef WAE_RNN_DETECTOR_H
#define WAE_RNN_DETECTOR_H
#ifdef __cplusplus
extern "C" {
#endif

#define RNN_DETECT_WINDOW 960
#define RNN_DETECT_BINS 481

int rnn_detect_size(void);   /* bytes of the state */
/* 0 = ok. The state keeps pointers into `model`: it must stay in place while the state is used. A copy (memcpy)
   of the state is a state of its own. */
int rnn_detect_init(void *state, const void *model, int model_size);
/* One frame of upstream's rnnoise_process_frame, with its own code, on two signals: `listen` (a state) hears `detect`
   and decides the gains; `signal` (a second state) pitch-filters `in`, applies them and gives `out`. 480 samples each,
   16-bit range; `out` is `in` 480 samples later. With `in` = `detect` 480 samples later the output is exactly
   upstream's. Returns the probability of speech. A silent `detect` leaves `in` as it is (but for the high-pass). */
float rnn_split_process(void *listen, void *signal, const float *detect, const float *in, float *out);
/* in: 481 real/imaginary pairs, out: 960 samples, not scaled. */
void rnn_detect_ifft(float *out, const float *in);

#ifdef __cplusplus
}
#endif
#endif
