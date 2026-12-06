/* The size of the picture that is encoded and sent, which can be smaller than the virtual output: the encoder scales in
 * its colour conversion, the phone stretches the picture over its screen, and touch coordinates are fractions of the
 * screen, so nothing else cares. Saves encode time and bitrate. */
#ifndef PDISP_CODEDSIZE_H
#define PDISP_CODEDSIZE_H

#define CODED_PERCENT_MIN 25
#define CODED_PERCENT_MAX 100

/* The coded size for an output of w x h at `percent` of its size in each direction (100 = as it is): multiples of 8, at
 * least 64, never larger than the output. Out of range percentages are clamped. */
void coded_size_for(unsigned w, unsigned h, unsigned percent, unsigned *cw, unsigned *ch);

#endif
