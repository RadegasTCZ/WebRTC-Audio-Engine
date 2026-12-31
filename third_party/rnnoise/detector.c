/* Copyright (c) 2024 Jean-Marc Valin
   Copyright (c) 2018 Gregor Richards
   Copyright (c) 2017 Mozilla
   Copyright (c) 2026 RadegasTCZ
   Local file of WebRTC Audio Engine (not upstream), with parts of upstream's denoise.c; BSD-3-Clause, see COPYING. */
/* Includes upstream's denoise.c (unmodified) to reach its static functions; rnn_detect_gains follows its
   rnnoise_process_frame up to the point where that starts to change the audio. */
#include "src/denoise.c"
#include "detector.h"

typedef char wae_check_window[RNN_DETECT_WINDOW == WINDOW_SIZE && RNN_DETECT_BINS == FREQ_SIZE ? 1 : -1];
typedef char wae_check_cpx[sizeof(kiss_fft_cpx) == 2 * sizeof(float) ? 1 : -1];

int rnn_detect_size(void) { return sizeof(DenoiseState); }

/* Like upstream's rnnoise_init + parse_weights, which do not check their allocations. */
int rnn_detect_init(void *state, const void *model, int model_size) {
  enum { kMaxArrays = 128 };
  DenoiseState *st = (DenoiseState *)state;
  const char *p = (const char *)model;
  int left = model_size, n = 0, ret;
  WeightArray *list = calloc(kMaxArrays + 1, sizeof(*list));   /* ends with name == NULL */
  if (list == NULL) return -1;
  while (left > 0) {
    const WeightHead *h = (const WeightHead *)p;
    if (n == kMaxArrays || left < WEIGHT_BLOCK_SIZE || h->size <= 0 || h->block_size < h->size ||
        h->block_size > left - WEIGHT_BLOCK_SIZE || h->name[sizeof(h->name) - 1] != 0) {
      free(list);
      return -1;
    }
    list[n].name = h->name;
    list[n].type = h->type;
    list[n].size = h->size;
    list[n].data = p + WEIGHT_BLOCK_SIZE;
    ++n;
    p += WEIGHT_BLOCK_SIZE + h->block_size;
    left -= WEIGHT_BLOCK_SIZE + h->block_size;
  }
  memset(st, 0, sizeof(*st));
  ret = init_rnnoise(&st->model, list);
  st->arch = rnn_select_arch();
  free(list);
  return ret;
}

float rnn_detect_gains(void *state, const float *in, float *gains, float close_factor) {
  static const float a_hp[2] = {-1.99599, 0.99600};
  static const float b_hp[2] = {-2, 1};
  DenoiseState *st = (DenoiseState *)state;
  kiss_fft_cpx X[FREQ_SIZE], P[FREQ_SIZE];
  float x[FRAME_SIZE], Ex[NB_BANDS], Ep[NB_BANDS], Exp[NB_BANDS], features[NB_FEATURES], g[NB_BANDS];
  float vad = 0;
  int i;
  rnn_biquad(x, st->mem_hp_x, in, b_hp, a_hp, FRAME_SIZE);
  if (rnn_compute_frame_features(st, X, P, Ex, Ep, Exp, features, x)) {   /* silence */
    for (i = 0; i < FREQ_SIZE; i++) gains[i] = 1.f;
    RNN_COPY(st->delayed_Ex, Ex, NB_BANDS);
    return 0;
  }
  compute_rnn(&st->model, &st->rnn, g, &vad, features, st->arch);
  for (i = 0; i < NB_BANDS; i++) {
    g[i] = MAX16(g[i], close_factor * st->lastg[i]);
    /* As upstream: when the energy rises, the slow closing starts from a lower gain. Otherwise a band that is open
       for the voice lets a sudden sound (a key press) through while it slides shut. */
    st->lastg[i] = MIN16(1.f, g[i] * (st->delayed_Ex[i] + 1e-3) / (Ex[i] + 1e-3));
  }
  RNN_COPY(st->delayed_Ex, Ex, NB_BANDS);
  interp_band_gain(gains, g);
  /* Upstream fills the bins below 20 kHz only (its memset counts bytes, not floats): no gain above. */
  for (i = eband20ms[NB_BANDS + 1]; i < FREQ_SIZE; i++) gains[i] = 0;
  return vad;
}

void rnn_detect_fft(float *out, const float *in) { forward_transform((kiss_fft_cpx *)out, in); }
void rnn_detect_ifft(float *out, const float *in) { inverse_transform(out, (const kiss_fft_cpx *)in); }
