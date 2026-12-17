CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Werror -g -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer
KERNEL_DIR ?= ../../../oe_knl
ifeq ($(wildcard $(KERNEL_DIR)),)
$(error KERNEL_DIR does not exist: $(KERNEL_DIR))
endif
NDS_DIR := $(abspath $(KERNEL_DIR)/tools/lib/nds)
LIBNDS_DIR := $(NDS_DIR)/file_p2p
LIBNDS := $(LIBNDS_DIR)/libnds.so
LIBNDS_DEPS := $(NDS_DIR)/Makefile $(LIBNDS_DIR)/Makefile \
		$(LIBNDS_DIR)/nds_api.c $(LIBNDS_DIR)/nds_api.h \
		$(LIBNDS_DIR)/nds_api_internal.h
CPPFLAGS += -I. -I$(LIBNDS_DIR)
LDFLAGS += -L$(LIBNDS_DIR) -Wl,-rpath,$(LIBNDS_DIR)
LDLIBS += -lnds -ldl

.PHONY: all clean

all: bench nds_multi_range_perf

bench: bench.c hbm_acl.c hbm_acl.h $(LIBNDS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ bench.c hbm_acl.c $(LDFLAGS) $(LDLIBS)

nds_multi_range_perf: nds_multi_range_perf.c hbm_acl.c hbm_acl.h $(LIBNDS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ nds_multi_range_perf.c hbm_acl.c \
		$(LDFLAGS) $(LDLIBS)

$(LIBNDS): $(LIBNDS_DEPS)
	$(MAKE) -C $(NDS_DIR) lib

clean:
	rm -f bench nds_multi_range_perf
