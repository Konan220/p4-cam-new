BUILD_DIR := build-mips
TOOLCHAIN := $(CURDIR)/toolchain-mips.cmake
DEPLOY_SRC := $(BUILD_DIR)/system/bin
# 新 SDK (2.2.0) rootfs system 模板目录（glibc）。
# 部署到此目录后，运行 board/build/zeratul/build_camera_system.sh 打包时，
# camera_app/app.conf 会自动进入 system 分区镜像。
# 注意: camera_app 位于 <sdk>/Application/camera_app/，
#       rootfs 位于 <sdk>/board/Ingenic-SDK-T32╱T33/resource/... 。
# 如需覆盖: make DEPLOY_DST=... deploy
DEPLOY_DST ?= $(CURDIR)/../../board/Ingenic-SDK-T32╱T33/resource/rootfs/zeratul/5.4.0/glibc/system/bin
NPROC := $(shell nproc 2>/dev/null || echo 2)

.PHONY: all clean

all: deploy

configure: $(BUILD_DIR)/Makefile

$(BUILD_DIR)/Makefile:
	@mkdir -p $(BUILD_DIR)
	cd $(BUILD_DIR) && cmake $(CURDIR) -DCMAKE_TOOLCHAIN_FILE=$(TOOLCHAIN)

build: configure
	@$(MAKE) -C $(BUILD_DIR) -j$(NPROC)

deploy: build
	@mkdir -p $(DEPLOY_DST)
	@cp -f $(DEPLOY_SRC)/camera_app $(DEPLOY_DST)/camera_app
	@cp -f $(DEPLOY_SRC)/app.conf $(DEPLOY_DST)/app.conf
	@echo "Deployed: $(DEPLOY_DST)/camera_app app.conf"

clean:
	@rm -rf $(BUILD_DIR)
	@rm -f $(DEPLOY_DST)/camera_app
	@rm -f $(DEPLOY_DST)/app.conf
	@echo "Clean done."
