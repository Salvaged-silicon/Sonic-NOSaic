# Builds libsai.so: this project's own minimal SAI, against OpenBCM's
# native bcm_* API (Option B -- no NOSaic code in this link line).
#
# Native 64-bit, not -m32 like ../OpenBCM/build-diagshell.sh: that flag was
# only ever there for Broadcom's old PLISIM co-simulation wire format (see
# make/Make.local's comment), not anything about our real hardware, which
# we drive through the genuinely-64-bit BDE kernel module. Building libsai.so
# 64-bit natively (PTRS_ARE_64BITS/LONGS_ARE_64BITS/PHYS_ADDRS_ARE_64BITS,
# same three defines make/Make.local adds for the SDK's own .a libraries --
# all of this has to agree with however they were built) means syncd, which
# is itself a normal 64-bit binary, can link straight against this as -lsai
# with no 32-bit toolchain/dependency chain needed just for that.
#
# Otherwise mirrors ../OpenBCM/build-diagshell.sh's approach (same .a
# libraries, same PLI/config stub sources) but links a -shared -fPIC
# library instead of an executable, and does NOT link socdiag.c -- that
# file's main() and command dispatch are the diag shell's own; this
# library calls the real SDK entry points directly (see src/sai_switch.c)
# instead of going through a CLI.
SDK := $(abspath ../OpenBCM/sdk-6.5.27)
OUT := libsai.so
SAI_ROOT := $(abspath ../../../src/sonic-sairedis/SAI)
SAI_INC := $(SAI_ROOT)/inc
SAI_EXPERIMENTAL := $(SAI_ROOT)/experimental
SAI_CUSTOM := $(SAI_ROOT)/custom

CC := gcc
BUILD := build

CFLAGS := -fPIC -DSYS_BE_PIO=0 -DSYS_BE_PACKET=0 -DSYS_BE_OTHER=0 \
  -D_REENTRANT -DUNIX \
  -DVENDOR_CALHOUN -DVENDOR_GAMMA -DVENDOR_BROADCOM \
  -DBCM_PLATFORM_STRING='"unix-linux-64"' \
  -DUSE_SCACHE_DIRTY_BIT -DINCLUDE_BFD -DINCLUDE_CHASSIS -DINCLUDE_CINT \
  -DINCLUDE_CUSTOMER -DINCLUDE_EDITLINE -DINCLUDE_I2C -DINCLUDE_L3 \
  -DINCLUDE_MEM_SCAN -DINCLUDE_PSTATS -DINCLUDE_PTP -DINCLUDE_RCPU \
  -DINCLUDE_TCB -DINCLUDE_TEST -DNOT_DNX_ONLY_SUPPORT -DBCM_RPC_SUPPORT \
  -DBCM_ESW_SUPPORT -DINCLUDE_LIB_CPUDB -DINCLUDE_LIB_CPUTRANS \
  -DINCLUDE_LIB_DISCOVER -DINCLUDE_LIB_STKTASK -DDISCOVER_APP_DATA_BOARDID \
  -DINCLUDE_LIB_CINT -DCINT_CONFIG_INCLUDE_SDK_SAL=1 \
  -DCINT_CONFIG_INCLUDE_PARSER=1 -DCINT_CONFIG_INCLUDE_CINT_LOAD=0 \
  -DBCM_API_VERBOSE_LOGGING=0 \
  -DPHYMOD_SUPPORT -DPHYMOD_TIER1_SUPPORT -DPHYMOD_INCLUDE_CUSTOM_CONFIG \
  -DPHYMOD_DIAG -DBROADCOM_DEBUG -DLE_HOST=1 -DNO_FRAMER_LIB_BUILD \
  -DUSE_LINUX_BDE_MMAP=1 -DINCLUDE_KNET \
  -DPTRS_ARE_64BITS -DLONGS_ARE_64BITS -DPHYS_ADDRS_ARE_64BITS \
  -Wall \
  -Wno-error=enum-int-mismatch -Wno-error=array-parameter= \
  -Wno-error=address -Wno-error=unused-value -Wno-error=unused-function \
  -Wno-error=cpp -Wno-error=array-bounds -Wno-error=strict-overflow \
  -Wno-error=unused-but-set-variable -Wno-error=unused-variable \
  -Wno-error=maybe-uninitialized -Wno-error=aggressive-loop-optimizations \
  -Wno-error=sizeof-pointer-div -Wno-error=memset-elt-size \
  -Wno-error=stringop-overflow -Wno-error=stringop-overread \
  -Wno-error=use-after-free -Wno-error=dangling-pointer \
  -Wno-error=format-truncation -Wno-error=incompatible-pointer-types \
  -g \
  -I$(SDK)/src/appl/cint -I$(SDK) -I$(SDK)/include \
  -I$(SDK)/src/soc/phy/chip/koi/merlin_koi_src \
  -I$(SDK)/libs/phymod/chip -I$(SDK)/libs/phymod/include \
  -I$(SDK)/src/soc/phy/chip/orca/eagle_orca_src \
  -I$(SDK)/src/soc/phy/phy8806x/include \
  -I$(SDK)/systems \
  -I$(SDK)/systems/bde/linux/include \
  -I$(SDK)/systems/linux/kernel/modules/include \
  -I$(SAI_INC) -I$(SAI_EXPERIMENTAL) -I$(SAI_CUSTOM) -Isrc

BDE_SOURCES := \
  $(SDK)/systems/bde/linux/user/linux-user-bde.c \
  $(SDK)/systems/bde/linux/shared/mpool.c \
  $(SDK)/systems/bde/pli/verinet.c \
  $(SDK)/systems/linux/kernel/user/shared/bcm-knet-kcom.c \
  $(SDK)/make/version.c

OUR_SOURCES := src/sai_entry.c src/sai_switch.c src/sai_port.c src/sai_vlan.c src/sai_fdb.c src/sai_bridge.c src/sai_virtual_router.c src/sai_router_interface.c src/sai_neighbor.c src/sai_next_hop.c src/sai_next_hop_group.c src/sai_route.c src/sai_hostif.c src/sai_stp.c src/sai_policer.c src/sai_lag.c src/sai_acl.c src/sai_qos.c src/bde_init.c src/phybus.c

BDE_OBJS := $(patsubst %.c,$(BUILD)/%.o,$(notdir $(BDE_SOURCES)))
OUR_OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(OUR_SOURCES)) $(BUILD)/scdmdio.o
STUB_OBJS := $(BUILD)/stub_config_defaults.o $(BUILD)/stub_pli_extras.o

vpath %.c $(SDK)/systems/linux/kernel/user/shared:$(SDK)/systems/bde/linux/user:$(SDK)/systems/bde/linux/shared:$(SDK)/systems/bde/pli:$(SDK)/make

ALLLIBS := $(wildcard $(SDK)/build/unix-linux-64/*.a)

TEST_OUT := test/sai_test

.PHONY: all clean test objects smoke
all: $(OUT)

test: $(TEST_OUT)

# Compiles our sources without linking: needs the SDK and SAI headers but
# not the SDK's built .a libraries.
objects: $(OUR_OBJS)

# Hardware-free load-and-query test (test/smoke.c), run by CI.
SMOKE_OUT := test/smoke
smoke: $(SMOKE_OUT)
	./$(SMOKE_OUT)

$(SMOKE_OUT): test/smoke.c $(OUT)
	$(CC) -Wall -Werror -I$(SAI_INC) -I$(SAI_EXPERIMENTAL) -I$(SAI_CUSTOM) -g \
	  test/smoke.c -o $(SMOKE_OUT) -L. -lsai -Wl,-rpath,'$$ORIGIN/..'

$(TEST_OUT): test/main.c $(OUT)
	$(CC) -I$(SAI_INC) -I$(SAI_EXPERIMENTAL) -I$(SAI_CUSTOM) -g \
	  test/main.c -o $(TEST_OUT) -L. -lsai -Wl,-rpath,'$$ORIGIN/..'

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(CFLAGS) -I$(SDK)/systems/bde/pli -c $< -o $@

$(BUILD)/%.o: src/%.c src/sai_nosaic_internal.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# GPL-2.0, in its own directory (see scdmdio/README.md). Plain C with no
# SDK headers, so it does not take the SDK's CFLAGS.
$(BUILD)/scdmdio.o: scdmdio/scdmdio.c scdmdio/scdmdio.h | $(BUILD)
	$(CC) -fPIC -Wall -Werror -O2 -g -c $< -o $@

$(BUILD)/stub_config_defaults.c: | $(BUILD)
	@printf '%s\n' \
	  '/* OpenBCM own sal/appl/config.c calls this expecting a generated,' \
	  ' * board-specific defaults file we do not have; empty satisfies it. */' \
	  'void sal_config_init_defaults(void) {}' \
	  > $@

$(BUILD)/stub_pli_extras.c: | $(BUILD)
	@printf '%s\n' \
	  '#include "verinet.h"' \
	  'int dmac_init(verinet_t *v) { return 0; }' \
	  'int intr_init(verinet_t *v) { return 0; }' \
	  'void intr_set_vector(verinet_t *v, pli_isr_t isr, void *isr_data) { }' \
	  > $@

$(BUILD)/stub_pli_extras.o: $(BUILD)/stub_pli_extras.c
	$(CC) $(CFLAGS) -I$(SDK)/systems/bde/pli -c $< -o $@

ifeq ($(ALLLIBS),)
$(OUT):
	@echo "error: no .a libraries found under $(SDK)/build/unix-linux-64 -- run make there first" >&2
	@exit 1
else
$(OUT): $(BDE_OBJS) $(OUR_OBJS) $(STUB_OBJS)
	$(CC) -shared -fPIC -o $(OUT) $^ \
	  -Wl,--start-group $(ALLLIBS) -Wl,--end-group \
	  -pthread -lm -lrt -ldl -lcjson
	@echo "Built $(OUT)"
endif

clean:
	rm -rf $(BUILD) $(OUT) $(TEST_OUT) $(SMOKE_OUT)
