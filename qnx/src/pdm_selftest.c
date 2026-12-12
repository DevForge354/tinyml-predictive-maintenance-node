/**
 * @file pdm_selftest.c
 * @brief Runs the firmware's own self-tests (features_selftest.c and
 *        inference_selftest.c, compiled unchanged) on QNX.
 *
 * Proves that the QNX gateway computes the same 59 features and the same NN/tree
 * classes as ml/ (Python) and the ESP32, on the 10 windows in ml/out/test_vectors.h.
 * Exit status 0 = both pass.
 */
#include <stdio.h>
#include "features.h"
#include "inference.h"

int main(void)
{
    const bool f_ok = features_selftest();
    const bool i_ok = inference_selftest();
    printf("pdm_selftest: features %s, inference %s\n", f_ok ? "PASS" : "FAIL", i_ok ? "PASS" : "FAIL");
    return (f_ok && i_ok) ? 0 : 1;
}
