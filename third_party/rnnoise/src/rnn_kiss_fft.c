/* Copyright (c) 2026 RadegasTCZ. Local file (not upstream), from the companion Noise Suppression plugin; BSD-3-Clause, see ../COPYING. */
/* Compiles upstream kiss_fft.c (RNNoise's Opus/CELT
   variant, symbols rnn_*) under a unique object-file name: MSBuild names objects after the source
   file, and another kiss_fft.c would overwrite kiss_fft.obj. It is not compiled on its own. */
#include "kiss_fft.c"
