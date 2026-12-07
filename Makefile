CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11 -fPIC -pthread -Iinclude
LDFLAGS ?= -pthread

CORE_SRC   := src/core/nvmestress_core.c
FALCON_SRC := src/falcon/falcon_engine.c src/falcon/main.c
STORM_SRC  := src/storm/storm_engine.c src/storm/main.c

SHARED_LIB := lib/libnvmestress.so
FALCON_BIN := bin/falcon
STORM_BIN  := bin/nvme_storm
PKG_NAME   := falcon_nvme_stress_suite
DIST_DIR   := dist
PKG_TAR    := $(DIST_DIR)/$(PKG_NAME)_linux_$(shell uname -m).tar.gz

.PHONY: all clean test package

all: $(SHARED_LIB) $(FALCON_BIN) $(STORM_BIN)

$(SHARED_LIB): $(CORE_SRC) src/falcon/falcon_engine.c src/storm/storm_engine.c include/nvmestress_core.h include/falcon_engine.h include/storm_engine.h
	@mkdir -p lib
	$(CC) $(CFLAGS) -shared -o $@ $(CORE_SRC) src/falcon/falcon_engine.c src/storm/storm_engine.c $(LDFLAGS)

$(FALCON_BIN): $(CORE_SRC) $(FALCON_SRC) include/nvmestress_core.h include/falcon_engine.h
	@mkdir -p bin
	$(CC) $(CFLAGS) -o $@ $(CORE_SRC) $(FALCON_SRC) $(LDFLAGS)

$(STORM_BIN): $(CORE_SRC) $(STORM_SRC) include/nvmestress_core.h include/storm_engine.h
	@mkdir -p bin
	$(CC) $(CFLAGS) -o $@ $(CORE_SRC) $(STORM_SRC) $(LDFLAGS)

package: all
	@chmod +x package.sh
	./package.sh

test: all
	python3 -m unittest discover -s tests -p "test_*.py" -v

clean:
	rm -rf bin/falcon bin/nvme_storm lib/libnvmestress.so $(DIST_DIR) $(PKG_NAME).tar.gz
