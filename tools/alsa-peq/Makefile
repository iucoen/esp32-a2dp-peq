CFLAGS = -O2 -g -std=gnu11 -Wall -Wextra -Werror -DPIC -fPIC -ffunction-sections -fdata-sections
LDFLAGS = -Wl,--gc-sections
CPPFLAGS = -MMD -MP

DSP_DIR = ../../components/audio_dsp
vpath %.c $(DSP_DIR)
CPPFLAGS += -I$(DSP_DIR)

PLUGIN = libasound_module_pcm_btpeq.so
TEST_HELPER = libpeq_shmem_test.so

.PHONY: all clean
all: $(PLUGIN)

OBJS := pcm_peq.o peq_shmem.o audio_dsp.o

audio_dsp.o: CPPFLAGS += -DAUDIO_DSP_USE_SIMD=1
pcm_peq.o: CPPFLAGS += $(shell pkg-config --cflags alsa)
$(PLUGIN): LDLIBS += $(shell pkg-config --libs-only-l alsa)
$(PLUGIN): LDFLAGS += $(shell pkg-config --libs-only-L alsa)

$(PLUGIN): exports.map $(OBJS)
	$(LINK.o) -shared -Wl,-z,defs,--version-script=exports.map $(OBJS) $(LDLIBS) -o $@

clean:
	$(RM) $(PLUGIN) $(TEST_HELPER) $(OBJS) $(OBJS:.o=.d)

-include $(OBJS:.o=.d)

.PHONY: test
$(TEST_HELPER): peq_shmem.c peq_shmem.h $(DSP_DIR)/audio_dsp.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror -fPIC \
		-I$(DSP_DIR) -shared $(LDFLAGS) peq_shmem.c -o $@

test: $(PLUGIN) $(TEST_HELPER)
	python3 test_pcm.py
