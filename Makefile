.PHONY: all build build_front build_esp prepare_web install install-firmware install-frontend

all: build install

build: build_esp build_front

build_esp:
	platformio run

build_front:
	@echo "Building frontend..."
	cd frontend && npm ci --legacy-peer-deps
	cd frontend && npm run build

install: install-firmware install-frontend

install-firmware:
	@echo "Uploading PlatformIO project..."
	platformio run --target upload

prepare_web: build_front
	@echo "Copying frontend build to data/..."
	mkdir -p data
	rm -rf data/web
	cp -r frontend/dist data/web
	find data/web -type f ! -name '*.gz' -exec gzip -9 -n -f {} \;
	@echo "Frontend files copied to data/"

install-frontend: prepare_web
	platformio run --target uploadfs
