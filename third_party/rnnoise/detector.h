/* Copyright (c) 2026 RadegasTCZ. Local file of WebRTC Audio Engine (not upstream); BSD-3-Clause, see COPYING. */
/* RNNoise as a detector: the gain it would apply per frequency, without touching any audio. Plus its 960-point
   transform. Nothing here allocates, except rnn_detect_init (freed again before it returns). */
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
/* in: 480 samples in 16-bit range. gains: 481 values (50 Hz apart). A gain falls at most by the factor
   `close_factor` per call, except when a sound suddenly gets louder: then it may close at once. Returns the probability of speech. */
float rnn_detect_gains(void *state, const float *in, float *gains, float close_factor);
/* out: 481 real/imaginary pairs, scaled by 1/960; rnn_detect_ifft is its exact inverse. */
void rnn_detect_fft(float *out, const float *in);
void rnn_detect_ifft(float *out, const float *in);

#ifdef __cplusplus
}
#endif
#endif
