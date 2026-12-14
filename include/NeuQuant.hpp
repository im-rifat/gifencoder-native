//
//  NeuQuant.hpp
//
//  Created by Rifat Rahman on 18/10/25.
//

#ifndef NeuQuant_hpp
#define NeuQuant_hpp

#include <stdint.h>   // for uint8_t
#include <limits.h>   // for INT_MAX
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NETSIZE 256

typedef struct NeuQuant {
    uint8_t* thepicture;
    int lengthcount;
    int samplefac;

    int network[NETSIZE][4];
    int netindex[256];

    int bias[NETSIZE];
    int freq[NETSIZE];
    int radpower[NETSIZE >> 3];

    int alphadec;
} NeuQuant;

/* Initialization */
void NeuQuant_init(NeuQuant* nq, uint8_t* thepic, int len, int sample);

/* Main processing. Returns a malloc'd 256*3 BGR palette, or NULL on allocation failure. */
uint8_t* NeuQuant_process(NeuQuant* nq);

/* Learning and map functions */
void learn(NeuQuant* nq);
void unbiasnet(NeuQuant* nq);
void inxbuild(NeuQuant* nq);
int NeuQuant_map(NeuQuant* nq, int b, int g, int r);

/* Network adjustment */
void altersingle(NeuQuant* nq, int alpha, int i, int b, int g, int r);
void alterneigh(NeuQuant* nq, int rad, int i, int b, int g, int r);
int contest(NeuQuant* nq, int b, int g, int r);

#ifdef __cplusplus
}
#endif

#endif /* NeuQuant_hpp */

