#
# sudo apt install libmosquitto-dev libmodbus-dev libcurl4-openssl-dev libcjson-dev
#

CC=gcc
CFLAGS_INCLUDE=-I/usr/include/modbus
CFLAGS_OPT_COMMON=-Wall -Wextra -Wpedantic -O3 -fstack-protector-strong
CFLAGS_OPT_STRICT=\
    -Wstrict-prototypes -Wold-style-definition \
    -Wno-cast-align -Wcast-qual -Wconversion \
    -Wfloat-equal -Wformat=2 -Wformat-security \
    -Winit-self -Wjump-misses-init -Wlogical-op -Wmissing-include-dirs \
    -Wnested-externs -Wpointer-arith -Wredundant-decls -Wshadow \
    -Wstrict-overflow=2 -Wswitch-default \
    -Wswitch-enum -Wundef -Wunreachable-code -Wunused \
    -Wwrite-strings -Wno-stringop-truncation
CFLAGS=$(CFLAGS_INCLUDE) $(CFLAGS_OPT_COMMON) $(CFLAGS_OPT_STRICT)
LDFLAGS=-lmosquitto -lmodbus -lcurl -lcjson
SOURCES=include/mqtt_linux.h include/config_linux.h include/request_linux.h
TARGET = evoaira100sg3tomqtt
HOSTNAME = $(shell hostname)
CFG_SRC := $(if $(wildcard $(TARGET).$(HOSTNAME).cfg),$(TARGET).$(HOSTNAME).cfg,$(TARGET).cfg)

##

$(TARGET): $(TARGET).c $(SOURCES)
	$(CC) $(CFLAGS) -o $(TARGET) $(TARGET).c $(LDFLAGS)
all: $(TARGET)
clean:
	rm -f $(TARGET) $(TARGET).armhf
format:
	clang-format-19 -i $(TARGET).c include/*.h
test: $(TARGET)
	./$(TARGET) --config $(CFG_SRC) --debug true
DEV_PACKAGES=libmosquitto-dev libmodbus-dev libcurl4-openssl-dev libcjson-dev
DEV_PACKAGES_ARMHF=$(addsuffix :armhf,$(DEV_PACKAGES))
install-dev:
	apt install -y $(DEV_PACKAGES)
remove-dev:
	apt purge -y $(DEV_PACKAGES)
install-dev-armhf:
	dpkg --add-architecture armhf
	apt update
	apt install -y gcc-arm-linux-gnueabihf $(DEV_PACKAGES_ARMHF)
remove-dev-armhf:
	apt purge -y gcc-arm-linux-gnueabihf $(DEV_PACKAGES_ARMHF)
	dpkg --remove-architecture armhf
	apt update

CROSS_CC_ARMHF=arm-linux-gnueabihf-gcc
$(TARGET).armhf: $(TARGET).c $(SOURCES)
	$(CROSS_CC_ARMHF) $(CFLAGS) -o $(TARGET).armhf $(TARGET).c $(LDFLAGS)
armhf: $(TARGET).armhf

.PHONY: all clean format test install-dev remove-dev install-dev-armhf remove-dev-armhf armhf

##

DEFAULT_DIR = /etc/default
TARGET_DIR = /usr/local/bin
SYSTEMD_DIR = /etc/systemd/system
define stop_systemd_service
	-systemctl stop $(1) 2>/dev/null || true
endef
define install_systemd_service
	-systemctl disable $(2) 2>/dev/null || true
	cp $(1).service $(SYSTEMD_DIR)/$(2).service
	systemctl daemon-reload
	systemctl enable $(2)
	systemctl start $(2) || echo "Warning: Failed to start $(2)"
endef
install_systemd_service: $(TARGET).service
	$(call install_systemd_service,$(TARGET),$(TARGET))
# 600: the host's config holds the evocloud login
install_default: $(CFG_SRC)
	@echo "installing config from $(CFG_SRC)"
	install -m 600 $(CFG_SRC) $(DEFAULT_DIR)/$(TARGET)
install_target: $(TARGET)
	$(call stop_systemd_service,$(TARGET))
	cp $(TARGET) $(TARGET_DIR)/$(TARGET)
# its huustool tool: linked where huustool finds the tools (and ./evoair.js runs on its own, after npm install)
TOOL = evoair
TOOL_DIR = /usr/local/lib/huustool
install_tool: $(TOOL).js
	mkdir -p $(TOOL_DIR)
	ln -sf $(CURDIR)/$(TOOL).js $(TOOL_DIR)/$(TOOL).js
install: install_target install_default install_systemd_service install_tool
restart:
	systemctl restart $(TARGET)
.PHONY: install install_target install_default install_systemd_service install_tool restart
