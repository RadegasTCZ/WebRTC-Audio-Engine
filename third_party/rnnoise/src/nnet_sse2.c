/* Copyright (c) 2026 RadegasTCZ. Local file (not upstream), from the companion Noise Suppression plugin; BSD-3-Clause, see ../COPYING. */
/* Compiles upstream nnet.c with the SSE2 setting of
   rnn_sse2.h. It is not compiled on its own. */
#include "rnn_sse2.h"
#include "nnet.c"

#if !defined(__SSE2__) || defined(NO_OPTIMIZATIONS) || defined(__AVX__)
#error "nnet.c must build vec.h's SSE2 path (vec_avx.h without AVX)"
#endif
