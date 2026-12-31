/* Copyright (c) 2024 Jean-Marc Valin
   Copyright (c) 2018 Gregor Richards
   Copyright (c) 2017 Mozilla
   Copyright (c) 2026 RadegasTCZ
   Local file of WebRTC Audio Engine (not upstream), with parts of upstream's denoise.c; BSD-3-Clause, see COPYING. */
/* Includes upstream's denoise.c (unmodified) to reach its static functions; rnn_split_process is its
   rnnoise_process_frame, line by line, with two inputs instead of one. */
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

float rnn_split_process(void *listen, void *signal, const float *detect, const float *in, float *out) {
  static const float a_hp[2] = {-1.99599, 0.99600};
  static const float b_hp[2] = {-2, 1};
  DenoiseState *st = (DenoiseState *)listen, *sg = (DenoiseState *)signal;
  kiss_fft_cpx X[FREQ_SIZE], P[FREQ_SIZE];
  float x[FRAME_SIZE], Ex[NB_BANDS], Ep[NB_BANDS], Exp[NB_BANDS], features[NB_FEATURES], g[NB_BANDS], gs[NB_BANDS];
  float gf[FREQ_SIZE] = {1};
  float vad_prob = 0;
  int i, silence;
  /* Listen. */
  rnn_biquad(x, st->mem_hp_x, detect, b_hp, a_hp, FRAME_SIZE);
  silence = rnn_compute_frame_features(st, X, P, Ex, Ep, Exp, features, x);
  if (!silence) {
    compute_rnn(&st->model, &st->rnn, g, &vad_prob, features, st->arch);
  }
  /* Upstream's delayed_Ex is the energy one frame back, as here. */
  for (i = 0; i < NB_BANDS && !silence; i++) {
    gs[i] = MAX16(g[i], .6f * st->lastg[i]);
    st->lastg[i] = MIN16(1.f, gs[i] * (st->delayed_Ex[i] + 1e-3) / (Ex[i] + 1e-3));
  }
  RNN_COPY(st->delayed_Ex, Ex, NB_BANDS);
  /* Process: the other signal's own spectrum and pitch (upstream's delayed_X, delayed_P, ...). */
  rnn_biquad(x, sg->mem_hp_x, in, b_hp, a_hp, FRAME_SIZE);
  rnn_compute_frame_features(sg, X, P, Ex, Ep, Exp, features, x);
  if (!silence) {
    rnn_pitch_filter(X, P, Ex, Ep, Exp, g);
    interp_band_gain(gf, gs);
    for (i = 0; i < FREQ_SIZE; i++) {
      X[i].r *= gf[i];
      X[i].i *= gf[i];
    }
  }
  frame_synthesis(sg, out, X);
  return vad_prob;
}

void rnn_detect_ifft(float *out, const float *in) { inverse_transform(out, (const kiss_fft_cpx *)in); }
