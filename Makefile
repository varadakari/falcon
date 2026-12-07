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
	@mkdir -p $(DIST_DIR)/$(PKG_NAME)/logs
	cp -r bin lib include src python configs tests Makefile README.md run_harness.py $(DIST_DIR)/$(PKG_NAME)/
	rm -rf $(DIST_DIR)/$(PKG_NAME)/python/nvme_stress_suite/__pycache__ $(DIST_DIR)/$(PKG_NAME)/tests/__pycache__
	tar -czf $(PKG_TAR) -C $(DIST_DIR) $(PKG_NAME)
	cp $(PKG_TAR) $(PKG_NAME).tar.gz
	@echo "=================================================================="
	@echo "Standalone package created:"
	@echo "  - $(PKG_TAR)"
	@echo "  - $(PKG_NAME).tar.gz"
	@echo "Extract and run on target machine:"
	@echo "  tar -xzf $(PKG_NAME).tar.gz && cd $(PKG_NAME)"
	@echo "  sudo ./run_harness.py -c configs/falcon_merlin_xr7620.yaml --io-mode cdb -t 300 --reset-interval 30"
	@echo "=================================================================="

test: all
	python3 -m unittest discover -s tests -p "test_*.py" -v

clean:
	rm -rf bin/falcon bin/nvme_storm lib/libnvmestress.so $(DIST_DIR) $(PKG_NAME).tar.gz
