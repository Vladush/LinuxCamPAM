
BUILD_DIR = build
CPU_CORES = $(shell nproc)

.PHONY: all clean install uninstall deb deps models test help

help:
	@echo "LinuxCamPAM Makefile"
	@echo "--------------------"
	@echo "make all       : Build the project"
	@echo "make install   : Install to system (requires sudo)"
	@echo "make uninstall : Remove from system (requires sudo)"
	@echo "make deb       : Generate Debian package (.deb)"
	@echo "make test      : Run authentication test"
	@echo "make clean     : Remove build artifacts"
	@echo "make deps      : Install system dependencies"
	@echo "make models    : Download required ONNX models"

# PAM does not look for modules under /usr/local, so the prefix is /usr.
all:
	@mkdir -p $(BUILD_DIR)
	@cmake -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
	@cmake --build $(BUILD_DIR) -j$(CPU_CORES)

models:
	@./scripts/download_models.sh

deps:
	@./scripts/install_deps.sh

install: all
	@echo "Installing to system..."
	@sudo cmake --install $(BUILD_DIR)
	@sudo systemctl daemon-reload
	@sudo systemctl enable linuxcampam
	@sudo pam-auth-update --enable linuxcampam
	@echo "Installation complete. Run 'sudo linuxcampam add <username>' to enroll."

uninstall:
	@echo "Removing LinuxCamPAM from system..."
	@sudo systemctl stop linuxcampam 2>/dev/null || true
	@sudo systemctl disable linuxcampam 2>/dev/null || true
	@sudo pam-auth-update --remove linuxcampam 2>/dev/null || true
	@for prefix in /usr /usr/local; do \
		sudo rm -f $$prefix/bin/linuxcampam $$prefix/bin/linuxcampamd \
			$$prefix/bin/check_opencl $$prefix/bin/linuxcampam-setup-config \
			$$prefix/bin/detect_opencl.sh \
			$$prefix/share/man/man1/linuxcampam.1 \
			$$prefix/share/man/man5/linuxcampam.conf.5 \
			$$prefix/share/man/man8/linuxcampamd.8 \
			$$prefix/share/man/man8/pam_linuxcampam.8; \
	done
	@for lib in /lib /lib64 /usr/lib /usr/lib64 /usr/local/lib /usr/local/lib64; do \
		sudo rm -f $$lib/security/pam_linuxcampam.so $$lib/*/security/pam_linuxcampam.so; \
	done
	@sudo rm -f /lib/systemd/system/linuxcampam.service \
		/usr/lib/systemd/system/linuxcampam.service \
		/etc/systemd/system/linuxcampam.service
	@sudo rm -f /usr/share/pam-configs/linuxcampam /var/log/linuxcampam.log
	@sudo rm -rf /usr/share/linuxcampam /var/log/linuxcampam
	@sudo systemctl daemon-reload 2>/dev/null || true
	@if [ "$(CONFIRM_PURGE)" != "1" ]; then \
		echo "Keeping /etc/linuxcampam (config and enrolled biometrics)."; \
		echo "Re-run with CONFIRM_PURGE=1 to remove it too."; \
	else \
		sudo rm -rf /etc/linuxcampam; \
	fi
	@echo "Uninstall complete."

deb:
	@echo "Building Debian package..."
	@dpkg-buildpackage -b -uc -us
	@echo "Package generated in parent directory:"
	@ls -lh ../linuxcampam_*.deb


# Docker Build Targets
docker-amd64:
	@echo "Building Docker (amd64)..."
	@docker build --platform linux/amd64 -t linuxcampam:amd64 -f docker/Dockerfile.amd64 .
	@echo "Verifying..."
	@docker run --rm --platform linux/amd64 --entrypoint /usr/bin/linuxcampam linuxcampam:amd64 help

docker-arm64:
	@echo "Building Docker (arm64)..."
	@docker build --platform linux/arm64 -t linuxcampam:aarch64 -f docker/Dockerfile.aarch64 .
	@echo "Verifying..."
	@docker run --rm --platform linux/arm64 --entrypoint /usr/bin/linuxcampam linuxcampam:aarch64 help

docker-riscv64:
	@echo "Building Docker (riscv64) - This may take a long time..."
	@docker build --platform linux/riscv64 -t linuxcampam:riscv64 -f docker/Dockerfile.riscv64 .
	@echo "Verifying..."
	@docker run --rm --platform linux/riscv64 --entrypoint /usr/bin/linuxcampam linuxcampam:riscv64 help

docker-i386:
	@echo "Building Docker (i386)..."
	@docker build --platform linux/386 -t linuxcampam:i386 -f docker/Dockerfile.i386 .
	@echo "Verifying..."
	@docker run --rm --platform linux/386 --entrypoint /usr/bin/linuxcampam linuxcampam:i386 help

test:
	@echo "Running authentication test..."
	@linuxcampam test

clean:
	@rm -rf $(BUILD_DIR)
	@rm -rf obj-x86_64-linux-gnu debian/.debhelper debian/linuxcampam debian/files debian/*.substvars debian/*.debhelper.log
	@echo "Cleaned."

