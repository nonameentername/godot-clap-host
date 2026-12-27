all: ubuntu mingw osxcross

dev-build:
	cmake -S . -B build/dev -DCMAKE_BUILD_TYPE=Debug
	cmake --build build/dev -j

format:
	clang-format -i src/*.cpp src/*.h

SHELL_COMMAND = bash

docker-ubuntu:
	docker build -t godot-claphost-ubuntu ./platform/ubuntu

shell-ubuntu: docker-ubuntu
	docker run -it --rm -v ${CURDIR}:${CURDIR} -w ${CURDIR} godot-claphost-ubuntu ${SHELL_COMMAND}

ubuntu: ubuntu-debug ubuntu-release

ubuntu-debug:
	$(MAKE) shell-ubuntu SHELL_COMMAND='./platform/ubuntu/build_debug.sh'

ubuntu-release:
	$(MAKE) shell-ubuntu SHELL_COMMAND='./platform/ubuntu/build_release.sh'

docker-mingw:
	docker build -t godot-claphost-mingw ./platform/mingw

shell-mingw: docker-mingw
	docker run -it --rm -v ${CURDIR}:${CURDIR} -w ${CURDIR} godot-claphost-mingw ${SHELL_COMMAND}

mingw: mingw-debug mingw-release

mingw-debug:
	$(MAKE) shell-mingw SHELL_COMMAND='./platform/mingw/build_debug.sh'

mingw-release:
	$(MAKE) shell-mingw SHELL_COMMAND='./platform/mingw/build_release.sh'

docker-osxcross:
	docker build -t godot-claphost-osxcross ./platform/osxcross

shell-osxcross: docker-osxcross
	docker run -it --rm -v ${CURDIR}:${CURDIR} -w ${CURDIR} godot-claphost-osxcross ${SHELL_COMMAND}

osxcross: osxcross-debug osxcross-release

osxcross-debug:
	$(MAKE) shell-osxcross SHELL_COMMAND='./platform/osxcross/build_debug.sh'

osxcross-release:
	$(MAKE) shell-osxcross SHELL_COMMAND='./platform/osxcross/build_release.sh'

clean:
	rm -rf build addons/audio-plugin-host vcpkg_installed

.PHONY: all dev-build format docker-ubuntu shell-ubuntu ubuntu ubuntu-debug ubuntu-release docker-mingw shell-mingw mingw mingw-debug mingw-release docker-osxcross shell-osxcross osxcross osxcross-debug osxcross-release clean
