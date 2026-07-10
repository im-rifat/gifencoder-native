//
//  NeuQuant.cpp
//
//  Created by Rifat Rahman on 18/10/25.
//
#include "NeuQuant.hpp"
#include <cstdlib>  // abs

/* Constants */
static const int netsize = 256;
static const int prime1 = 499;
static const int prime2 = 491;
static const int prime3 = 487;
static const int prime4 = 503;
static const int minpicturebytes = 3 * prime4;

static const int maxnetpos = (netsize - 1);
static const int netbiasshift = 4;
static const int ncycles = 100;

static const int intbiasshift = 16;
static const int intbias = 1 << intbiasshift;
static const int gammashift = 10;
static const int gamma = 1 << gammashift;
static const int betashift = 10;
static const int beta = intbias >> betashift;
static const int betagamma = intbias << (gammashift - betashift);

static const int initrad = netsize >> 3;
static const int radiusbiasshift = 6;
static const int radiusbias = 1 << radiusbiasshift;
static const int initradius = initrad * radiusbias;
static const int radiusdec = 30;

static const int alphabiasshift = 10;
static const int initalpha = 1 << alphabiasshift;
static const int radbiasshift = 8;
static const int radbias = 1 << radbiasshift;
static const int alpharadbshift = alphabiasshift + radbiasshift;
static const int alpharadbias = 1 << alpharadbshift;

/* Initialize NeuQuant network */
void NeuQuant_init(NeuQuant* nq, uint8_t* thepic, int len, int sample) {
    nq->thepicture = thepic;
    nq->lengthcount = len;
    nq->samplefac = sample;

    for (int i = 0; i < netsize; i++) {
        nq->network[i][0] = nq->network[i][1] = nq->network[i][2] = (i << (netbiasshift + 8)) / netsize;
        nq->freq[i] = intbias / netsize;
        nq->bias[i] = 0;
    }
}

/* Generate color map */
uint8_t* colorMap(NeuQuant* nq) {
    uint8_t* map = (uint8_t*)malloc(3 * netsize);
    int index[netsize];
    for (int i = 0; i < netsize; i++)
        index[nq->network[i][3]] = i;

    int k = 0;
    for (int i = 0; i < netsize; i++) {
        int j = index[i];
        map[k++] = (uint8_t)nq->network[j][0];
        map[k++] = (uint8_t)nq->network[j][1];
        map[k++] = (uint8_t)nq->network[j][2];
    }
    return map;
}

/* Build netindex for lookup */
void inxbuild(NeuQuant* nq) {
    int i, j, smallpos, smallval;
    int* p;
    int* q;
    int previouscol = 0, startpos = 0;

    for (i = 0; i < netsize; i++) {
        p = nq->network[i];
        smallpos = i;
        smallval = p[1];

        for (j = i + 1; j < netsize; j++) {
            q = nq->network[j];
            if (q[1] < smallval) {
                smallpos = j;
                smallval = q[1];
            }
        }

        q = nq->network[smallpos];
        if (i != smallpos) {
            int tmp;
            for (int k = 0; k < 4; k++) {
                tmp = q[k];
                q[k] = p[k];
                p[k] = tmp;
            }
        }

        if (smallval != previouscol) {
            nq->netindex[previouscol] = (startpos + i) >> 1;
            for (j = previouscol + 1; j < smallval; j++)
                nq->netindex[j] = i;
            previouscol = smallval;
            startpos = i;
        }
    }
    nq->netindex[previouscol] = (startpos + maxnetpos) >> 1;
    for (j = previouscol + 1; j < 256; j++)
        nq->netindex[j] = maxnetpos;
}

/* Move neuron towards BGR by factor alpha */
void altersingle(NeuQuant* nq, int alpha, int i, int b, int g, int r) {
    int* n = nq->network[i];
    n[0] -= (alpha * (n[0] - b)) / initalpha;
    n[1] -= (alpha * (n[1] - g)) / initalpha;
    n[2] -= (alpha * (n[2] - r)) / initalpha;
}

/* Move neighboring neurons */
void alterneigh(NeuQuant* nq, int rad, int i, int b, int g, int r) {
    int j, k, lo, hi, a, m;
    int* p;

    lo = i - rad;
    if (lo < -1) lo = -1;
    hi = i + rad;
    if (hi > netsize) hi = netsize;

    j = i + 1;
    k = i - 1;
    m = 1;
    while ((j < hi) || (k > lo)) {
        a = nq->radpower[m++];
        if (j < hi) {
            p = nq->network[j++];
            p[0] -= (a * (p[0] - b)) / alpharadbias;
            p[1] -= (a * (p[1] - g)) / alpharadbias;
            p[2] -= (a * (p[2] - r)) / alpharadbias;
        }
        if (k > lo) {
            p = nq->network[k--];
            p[0] -= (a * (p[0] - b)) / alpharadbias;
            p[1] -= (a * (p[1] - g)) / alpharadbias;
            p[2] -= (a * (p[2] - r)) / alpharadbias;
        }
    }
}

/* Find best matching neuron */
int contest(NeuQuant* nq, int b, int g, int r) {
    int bestd = 1 << 30;
    int bestbiasd = bestd;
    int bestpos = -1;
    int bestbiaspos = -1;

    for (int i = 0; i < netsize; i++) {
        int* n = nq->network[i];
        int dist = abs(n[0] - b) + abs(n[1] - g) + abs(n[2] - r);

        if (dist < bestd) {
            bestd = dist;
            bestpos = i;
        }

        int biasdist = dist - (nq->bias[i] >> (intbiasshift - netbiasshift));
        if (biasdist < bestbiasd) {
            bestbiasd = biasdist;
            bestbiaspos = i;
        }

        int betafreq = nq->freq[i] >> betashift;
        nq->freq[i] -= betafreq;
        nq->bias[i] += betafreq << gammashift;
    }

    nq->freq[bestpos] += beta;
    nq->bias[bestpos] -= betagamma;

    return bestbiaspos;
}

/* Main learning loop */
void learn(NeuQuant* nq) {
    int alpha = initalpha;
    int radius = initradius;
    int rad = radius >> radiusbiasshift;
    if (rad <= 1) rad = 0;

    for (int i = 0; i < rad; i++)
        nq->radpower[i] = alpha * (((rad * rad - i * i) * radbias) / (rad * rad));

    int step;
    if (nq->lengthcount < minpicturebytes)
        step = 3;
    else if (nq->lengthcount % prime1 != 0)
        step = 3 * prime1;
    else if (nq->lengthcount % prime2 != 0)
        step = 3 * prime2;
    else if (nq->lengthcount % prime3 != 0)
        step = 3 * prime3;
    else
        step = 3 * prime4;

    int samplepixels = nq->lengthcount / (3 * nq->samplefac);
    int delta = samplepixels / ncycles;
    int pix = 0;

    for (int i = 0; i < samplepixels; i++) {
        int b = nq->thepicture[pix + 0] << netbiasshift;
        int g = nq->thepicture[pix + 1] << netbiasshift;
        int r = nq->thepicture[pix + 2] << netbiasshift;

        int j = contest(nq, b, g, r);
        altersingle(nq, alpha, j, b, g, r);
        if (rad != 0) alterneigh(nq, rad, j, b, g, r);

        pix += step;
        if (pix >= nq->lengthcount) pix -= nq->lengthcount;

        if (delta == 0) delta = 1;
        if (i % delta == 0) {
            alpha -= alpha / (30 + (nq->samplefac - 1) / 3);
            radius -= radius / radiusdec;
            rad = radius >> radiusbiasshift;
            if (rad <= 1) rad = 0;
            for (j = 0; j < rad; j++)
                nq->radpower[j] = alpha * (((rad * rad - j * j) * radbias) / (rad * rad));
        }
    }
}

/* Unbias network to 0..255 */
void unbiasnet(NeuQuant* nq) {
    for (int i = 0; i < netsize; i++) {
        nq->network[i][0] >>= netbiasshift;
        nq->network[i][1] >>= netbiasshift;
        nq->network[i][2] >>= netbiasshift;
        nq->network[i][3] = i;
    }
}

/* Map BGR to nearest color index */
int NeuQuant_map(NeuQuant* nq, int b, int g, int r) {
    int bestd = 1000;
    int best = -1;
    int i = nq->netindex[g];
    int j = i - 1;

    while ((i < netsize) || (j >= 0)) {
        if (i < netsize) {
            int* p = nq->network[i];
            int dist = abs(p[1] - g);
            if (dist >= bestd) i = netsize;
            else {
                int a = abs(p[0] - b);
                dist += a;
                if (dist < bestd) {
                    a = abs(p[2] - r);
                    dist += a;
                    if (dist < bestd) {
                        bestd = dist;
                        best = p[3];
                    }
                }
                i++;
            }
        }
        if (j >= 0) {
            int* p = nq->network[j];
            int dist = abs(g - p[1]);
            if (dist >= bestd) j = -1;
            else {
                int a = abs(p[0] - b);
                dist += a;
                if (dist < bestd) {
                    a = abs(p[2] - r);
                    dist += a;
                    if (dist < bestd) {
                        bestd = dist;
                        best = p[3];
                    }
                }
                j--;
            }
        }
    }
    return best;
}

/* Process function */
uint8_t* NeuQuant_process(NeuQuant* nq) {
    learn(nq);
    unbiasnet(nq);
    inxbuild(nq);
    return colorMap(nq);
}
