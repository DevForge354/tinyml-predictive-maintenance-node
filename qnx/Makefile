# QNX 8.0 gateway for the TinyML predictive-maintenance node.
#
#   source ~/qnx800/qnxsdp-env.sh && make          # cross-compile for QNX 8.0 x86_64 (qcc)
#   make HOST=1                                    # build for the Linux host (gcc) to test
#   make deploy                                    # copy binaries into the running QEMU target (root's home)
#
# Shares components/features/*.c and components/inference/inference_selftest.c with
# the ESP32 firmware unchanged; compat/ provides the few ESP-IDF headers they use.
# -iquote (not -I): the project's features.h must not shadow the C library's <features.h>.

ROOT   := ..
ifdef HOST
CC     := gcc
OUT    := build-host
LIBS   := -lm -lpthread
else
CC     := qcc -Vgcc_ntox86_64
OUT    := build-qnx
LIBS   := -lm -lsocket
endif

CFLAGS := -O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
          -iquote compat -iquote src -iquote $(ROOT)/components/features/include \
          -iquote $(ROOT)/components/inference/include -iquote $(ROOT)/ml/out

SHARED := $(ROOT)/components/features/features.c compat/dsps_fft2r.c src/inference_qnx.c

ifdef HOST
all: $(OUT)/pdm_selftest $(OUT)/pdm_gateway $(OUT)/pdm_cpuload
else
all: $(OUT)/pdm_selftest $(OUT)/pdm_gateway $(OUT)/pdm_cpuload $(OUT)/pdm_supervisor   # supervisor: QNX resmgr API
endif

$(OUT):
	mkdir -p $@

$(OUT)/pdm_selftest: src/pdm_selftest.c $(SHARED) $(ROOT)/components/features/features_selftest.c \
                     $(ROOT)/components/inference/inference_selftest.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

$(OUT)/pdm_gateway: src/pdm_gateway.c src/pdm_engine.c src/mqtt_lite.c $(SHARED) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

$(OUT)/pdm_supervisor: src/pdm_supervisor.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

$(OUT)/pdm_cpuload: src/pdm_cpuload.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

SSH_OPTS := -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR
deploy: all
	sshpass -p root scp $(SSH_OPTS) -P 2222 $(OUT)/pdm_* root@localhost:

clean:
	rm -rf build-host build-qnx

.PHONY: all deploy clean
