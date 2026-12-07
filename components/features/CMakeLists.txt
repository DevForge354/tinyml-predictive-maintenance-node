# Feature extraction (C port of ml/features.py). ml/out holds the exported
# model parameters (norm_params.h) and the Python reference windows (test_vectors.h).
idf_component_register(SRCS "features.c" "features_selftest.c"
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "../../ml/out"
                       PRIV_REQUIRES esp_timer)
