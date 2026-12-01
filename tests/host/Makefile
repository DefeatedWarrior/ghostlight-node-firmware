# Host-side unit tests and libFuzzer targets for the firmware components.
# Plain C, no ESP-IDF needed: stubs/ stands in for the ESP-IDF headers and
# fakes.c for the functions behind them. See docs/DEVELOPING.md ("Tests").
#
#   make test                 unit tests + fuzz seeds replayed (ASan + UBSan)
#   make fuzz                 build the libFuzzer targets (needs LLVM clang)
#   make fuzz-run FUZZ_TIME=60   run each fuzzer for FUZZ_TIME seconds
#   make seeds                regenerate the binary seed corpus
#   make clean

ROOT     := ../..
COMP     := $(ROOT)/components
BUILD    := build

CC       ?= cc
# libFuzzer is not in Apple clang: use Homebrew LLVM when it is there
FUZZ_CC  ?= $(firstword $(wildcard /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang) clang)
FUZZ_TIME ?= 60

INCLUDES := -Istubs -I. -Ithird_party/cJSON \
            -I$(COMP)/board/include \
            -I$(COMP)/config_manager/include \
            -I$(COMP)/storage_manager/include \
            -I$(COMP)/merge_engine/include \
            -I$(COMP)/artnet_receiver/include \
            -I$(COMP)/sacn_receiver/include \
            -I$(COMP)/port_rules/include \
            -I$(COMP)/source_monitor/include \
            -I$(COMP)/network_manager

WARN     := -Wall -Wextra -Werror -Wno-unused-parameter -Wno-deprecated-declarations
SAN      := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
CFLAGS_T := -std=gnu11 -g -O1 $(WARN) $(SAN) $(INCLUDES)
CFLAGS_F := -std=gnu11 -g -O1 $(WARN) -fno-omit-frame-pointer $(INCLUDES)

CJSON    := third_party/cJSON/cJSON.c
FAKES    := fakes.c
CONFIG_C := $(COMP)/config_manager/config_manager.c
MERGE_C  := $(COMP)/merge_engine/merge_engine.c
RULES_C  := $(COMP)/port_rules/port_rules.c
SRCMON_C := $(COMP)/source_monitor/source_monitor.c
DNS_C    := $(COMP)/network_manager/dns_reply.c
ETHW_C   := $(COMP)/network_manager/eth_watch.c
FWTAG_C  := $(COMP)/web_server/fw_tag.c
STREAM_C := $(COMP)/web_server/web_stream.c
# esp_dmx's receive path gets its own stubs, and is vendored code, so no -Werror.
# It reads RDM fields unaligned on purpose (Xtensa allows it): no alignment check
DMX_SRC  := $(COMP)/esp_dmx/src
DMX_INC  := -Istubs_dmx -I$(DMX_SRC) -I.
CFLAGS_D := -std=gnu11 -g -O1 -Wall -Wno-unknown-pragmas $(SAN) -fno-sanitize=alignment $(DMX_INC) -include sdkconfig.h
# test_dmx_rdm runs the whole driver, so it has a fuller FreeRTOS, UART and timer.
# Filling locals with junk shows what would leak on to the wire.
AUTO_INIT := $(shell $(CC) -ftrivial-auto-var-init=pattern -E -x c /dev/null >/dev/null 2>&1 && echo -ftrivial-auto-var-init=pattern)
RDM_SRC  := $(addprefix $(DMX_SRC)/dmx/,driver.c io.c service.c parameter.c device.c tap.c) \
            $(DMX_SRC)/rdm/driver.c $(DMX_SRC)/rdm/responder.c \
            $(wildcard $(DMX_SRC)/rdm/responder/*.c $(DMX_SRC)/rdm/controller/*.c)
CFLAGS_R := -std=gnu11 -g -O1 -Wall -Wno-unknown-pragmas $(SAN) -fno-sanitize=alignment $(AUTO_INIT) \
            -Istubs_rdm -Istubs_dmx -I$(DMX_SRC) -I. -include freertos/FreeRTOS.h

# test_dmx_handler: the real dmx_handler.c on esp_dmx's real headers, driver faked.
# uint32_t is unsigned long on Xtensa and not here, hence no format check.
HANDLER_C := $(COMP)/dmx_handler/dmx_handler.c
CFLAGS_H := -std=gnu11 -g -O1 -Wall -Wno-unknown-pragmas -Wno-format $(SAN) -fno-sanitize=alignment $(AUTO_INIT) \
            -Istubs_handler -Istubs_rdm -Istubs_dmx -Istubs -I$(DMX_SRC) -I. \
            -I$(COMP)/dmx_handler -I$(COMP)/dmx_handler/include -I$(COMP)/board/include \
            -I$(COMP)/config_manager/include -include stubs/sdkconfig.h -include handler_host.h

# test_rdm_bridge: the real rdm_bridge.c, dmx_handler and Art-Net faked.
BRIDGE_C := $(COMP)/rdm_bridge/rdm_bridge.c
CFLAGS_B := $(CFLAGS_H) -Istubs_bridge -I$(COMP)/rdm_bridge -I$(COMP)/rdm_bridge/include \
            -I$(COMP)/artnet_receiver/include

TESTS    := test_artnet test_sacn test_merge test_config test_config_rev1 test_rules test_srcmon test_dns test_eth_watch test_fwtag test_webstream test_dmx_rx test_dmx_rdm test_dmx_handler test_rdm_bridge
FUZZERS  := fuzz_artnet fuzz_sacn fuzz_config
HDRS     := $(wildcard stubs/*.h stubs/*/*.h) fakes.h test.h packets.h

.PHONY: all test fuzz fuzz-run seeds clean
all: test

# ---- unit tests -------------------------------------------------------------

$(BUILD)/test_artnet: test_artnet.c $(COMP)/artnet_receiver/artnet_receiver.c $(FAKES) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ test_artnet.c $(FAKES)

$(BUILD)/test_sacn: test_sacn.c $(COMP)/sacn_receiver/sacn_receiver.c $(FAKES) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ test_sacn.c $(FAKES)

$(BUILD)/test_merge: test_merge.c $(MERGE_C) $(FAKES) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ test_merge.c $(MERGE_C) $(FAKES)

$(BUILD)/test_config: test_config.c $(CONFIG_C) $(CJSON) $(FAKES) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ test_config.c $(CONFIG_C) $(CJSON) $(FAKES)

# The same tests on a board with line bias switches (Ghostlight rev1)
$(BUILD)/test_config_rev1: test_config.c $(CONFIG_C) $(CJSON) $(FAKES) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -DHOST_BOARD_GHOSTLIGHT_REV1 -o $@ test_config.c $(CONFIG_C) $(CJSON) $(FAKES)

$(BUILD)/test_rules: test_rules.c $(RULES_C) $(CONFIG_C) $(CJSON) $(FAKES) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ test_rules.c $(RULES_C) $(CONFIG_C) $(CJSON) $(FAKES)

$(BUILD)/test_srcmon: test_srcmon.c $(SRCMON_C) $(FAKES) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ test_srcmon.c $(SRCMON_C) $(FAKES)

$(BUILD)/test_dns: test_dns.c $(DNS_C) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ test_dns.c $(DNS_C)

$(BUILD)/test_eth_watch: test_eth_watch.c $(ETHW_C) $(COMP)/network_manager/eth_watch.h | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ test_eth_watch.c $(ETHW_C)

$(BUILD)/test_fwtag: test_fwtag.c $(FWTAG_C) $(COMP)/web_server/fw_tag.h test.h | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ test_fwtag.c $(FWTAG_C)

$(BUILD)/test_dmx_rx: test_dmx_rx.c $(DMX_SRC)/dmx/hal/uart.c $(DMX_SRC)/dmx/io.c $(DMX_SRC)/dmx/tap.c $(DMX_SRC)/dmx/include/service.h $(DMX_SRC)/dmx/include/tap.h $(wildcard stubs_dmx/*.h stubs_dmx/*/*.h) test.h | $(BUILD)
	$(CC) $(CFLAGS_D) -o $@ test_dmx_rx.c $(DMX_SRC)/dmx/io.c $(DMX_SRC)/dmx/tap.c

$(BUILD)/test_webstream: test_webstream.c $(STREAM_C) $(COMP)/web_server/web_stream.h $(CJSON) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -I$(COMP)/web_server -o $@ test_webstream.c $(STREAM_C) $(CJSON)

$(BUILD)/test_dmx_rdm: test_dmx_rdm.c $(RDM_SRC) $(wildcard $(DMX_SRC)/dmx/hal/*.c $(DMX_SRC)/*/include/*.h $(DMX_SRC)/dmx/hal/include/*.h stubs_rdm/*.h stubs_rdm/*/*.h stubs_dmx/*.h stubs_dmx/*/*.h) | $(BUILD)
	$(CC) $(CFLAGS_R) -o $@ test_dmx_rdm.c $(RDM_SRC)

$(BUILD)/test_dmx_handler: test_dmx_handler.c $(HANDLER_C) $(COMP)/dmx_handler/include/dmx_handler.h $(wildcard stubs_handler/*.h stubs_handler/*/*.h stubs_rdm/*/*.h) test.h | $(BUILD)
	$(CC) $(CFLAGS_H) -o $@ test_dmx_handler.c

$(BUILD)/test_rdm_bridge: test_rdm_bridge.c $(BRIDGE_C) $(COMP)/rdm_bridge/include/rdm_bridge.h $(wildcard stubs_bridge/*/*.h stubs_handler/*.h stubs_handler/*/*.h) test.h | $(BUILD)
	$(CC) $(CFLAGS_B) -o $@ test_rdm_bridge.c

# The fuzz harnesses with a plain main() that runs every file given to it:
# replays the seed corpus under the unit-test compiler (no libFuzzer needed)
$(BUILD)/replay_artnet: fuzz/fuzz_artnet.c fuzz/replay_main.c $(COMP)/artnet_receiver/artnet_receiver.c $(FAKES) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ fuzz/fuzz_artnet.c fuzz/replay_main.c $(FAKES)

$(BUILD)/replay_sacn: fuzz/fuzz_sacn.c fuzz/replay_main.c $(COMP)/sacn_receiver/sacn_receiver.c $(FAKES) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ fuzz/fuzz_sacn.c fuzz/replay_main.c $(FAKES)

$(BUILD)/replay_config: fuzz/fuzz_config.c fuzz/replay_main.c $(CONFIG_C) $(CJSON) $(FAKES) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS_T) -o $@ fuzz/fuzz_config.c fuzz/replay_main.c $(CONFIG_C) $(CJSON) $(FAKES)

test: $(addprefix $(BUILD)/,$(TESTS)) $(addprefix $(BUILD)/replay_,artnet sacn config)
	@set -e; for t in $(TESTS); do echo "== $$t"; ./$(BUILD)/$$t; done
	@set -e; for f in artnet sacn config; do \
	    echo "== replay fuzz/seeds/$$f"; ./$(BUILD)/replay_$$f fuzz/seeds/$$f/*; done
	@echo "All host tests passed."

# ---- fuzzers ----------------------------------------------------------------

$(BUILD)/fuzz_artnet: fuzz/fuzz_artnet.c $(COMP)/artnet_receiver/artnet_receiver.c $(FAKES) $(HDRS) | $(BUILD)
	$(FUZZ_CC) $(CFLAGS_F) -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -o $@ fuzz/fuzz_artnet.c $(FAKES)

$(BUILD)/fuzz_sacn: fuzz/fuzz_sacn.c $(COMP)/sacn_receiver/sacn_receiver.c $(FAKES) $(HDRS) | $(BUILD)
	$(FUZZ_CC) $(CFLAGS_F) -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -o $@ fuzz/fuzz_sacn.c $(FAKES)

$(BUILD)/fuzz_config: fuzz/fuzz_config.c $(CONFIG_C) $(CJSON) $(FAKES) $(HDRS) | $(BUILD)
	$(FUZZ_CC) $(CFLAGS_F) -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -o $@ fuzz/fuzz_config.c $(CONFIG_C) $(CJSON) $(FAKES)

fuzz: $(addprefix $(BUILD)/,$(FUZZERS))

# New corpus entries go to build/corpus/<name>; fuzz/seeds stays read-only.
# Inputs are capped at the firmware's receive buffer (Art-Net 640, sACN 700
# bytes) and the config file limit (8 KiB).
fuzz-run: fuzz
	@set -e; for f in artnet:640 sacn:700 config:8192; do \
	    n=$${f%%:*}; len=$${f##*:}; mkdir -p $(BUILD)/corpus/$$n; \
	    echo "== fuzz_$$n for $(FUZZ_TIME) s"; \
	    ./$(BUILD)/fuzz_$$n -max_total_time=$(FUZZ_TIME) -max_len=$$len -print_final_stats=1 \
	        -artifact_prefix=$(BUILD)/crash-$$n- -dict=fuzz/$$n.dict \
	        $(BUILD)/corpus/$$n fuzz/seeds/$$n; \
	done

# ---- seed corpus --------------------------------------------------------------

$(BUILD)/make_seeds: fuzz/make_seeds.c packets.h | $(BUILD)
	$(CC) -std=gnu11 -Wall -Wextra -Werror -I. -o $@ fuzz/make_seeds.c

seeds: $(BUILD)/make_seeds
	./$(BUILD)/make_seeds fuzz/seeds

$(BUILD):
	mkdir -p $@

clean:
	rm -rf $(BUILD)
