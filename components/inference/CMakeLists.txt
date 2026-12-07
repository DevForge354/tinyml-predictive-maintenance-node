# On-device classifier: int8 NN (TensorFlow Lite Micro) and the baseline decision
# tree. ml/out holds the exported model, normalisation, tree and test vectors.
idf_component_register(SRCS "inference.cc" "inference_selftest.c"
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "../../ml/out"
                       REQUIRES features
                       PRIV_REQUIRES esp_timer)
