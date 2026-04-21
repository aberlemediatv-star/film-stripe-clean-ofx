# DaVinci Resolve: build uses the OpenFX headers + Support library shipped with Resolve (macOS path):
OPENFX_SDK ?= /Library/Application\ Support/Blackmagic\ Design/DaVinci\ Resolve/Developer/OpenFX
SUPPORT_LIB := $(OPENFX_SDK)/Support/Library
#
# Resolve loads OFX from the standard locations, e.g. on macOS:
#   /Library/OFX/Plugins                    (all users — needs sudo for install)
#   $(HOME)/Library/OFX/Plugins             (current user — use install-resolve-user)
# After installing, quit and restart Resolve. Find it under OpenFX → IMH Group Plugins → Film → Restore.

UNAME_SYSTEM := $(shell uname -s)

INCLUDES = -fvisibility=hidden \
	-I$(OPENFX_SDK)/OpenFX-1.4/include \
	-I$(OPENFX_SDK)/Support/include

PLUGIN_NAME = FilmStripeClean

# macOS: default universal binary (Apple Silicon + Intel). Override if needed, e.g.:
#   make ARCH_FLAGS='-arch x86_64'     # Intel-only Mac without arm64 slice in Xcode
#   make ARCH_FLAGS='-arch arm64'      # arm64-only (smaller; Rosetta hosts cannot load x86_64 slice)
ifeq ($(UNAME_SYSTEM), Linux)
	CXXFLAGS = $(INCLUDES) -fPIC
	LDFLAGS = -shared -fvisibility=hidden
	BUNDLE_DIR = $(PLUGIN_NAME).ofx.bundle/Contents/Linux-x86-64/
else
	ARCH_FLAGS ?= -arch arm64 -arch x86_64
	CXXFLAGS = $(INCLUDES) $(ARCH_FLAGS)
	LDFLAGS = -bundle -fvisibility=hidden $(ARCH_FLAGS)
	BUNDLE_DIR = $(PLUGIN_NAME).ofx.bundle/Contents/MacOS/
	BUNDLE_CONTENTS = $(PLUGIN_NAME).ofx.bundle/Contents
endif

SUPPORT_OBJS = ofxsCore.o ofxsImageEffect.o ofxsInteract.o ofxsLog.o ofxsMultiThread.o \
	ofxsParams.o ofxsProperty.o ofxsPropertyValidation.o

$(PLUGIN_NAME).ofx: FilmStripeCleanPlugin.o $(SUPPORT_OBJS)
	$(CXX) $^ -o $@ $(LDFLAGS)
	mkdir -p "$(BUNDLE_DIR)"
	cp "$(PLUGIN_NAME).ofx" "$(BUNDLE_DIR)"
ifeq ($(UNAME_SYSTEM), Darwin)
	mkdir -p "$(BUNDLE_CONTENTS)"
	cp Info.plist "$(BUNDLE_CONTENTS)/Info.plist"
endif

FilmStripeCleanPlugin.o: FilmStripeCleanPlugin.cpp FilmStripeCleanPlugin.h
	$(CXX) -c FilmStripeCleanPlugin.cpp $(CXXFLAGS)

ofxsCore.o: $(SUPPORT_LIB)/ofxsCore.cpp
	$(CXX) -c "$<" $(CXXFLAGS)

ofxsImageEffect.o: $(SUPPORT_LIB)/ofxsImageEffect.cpp
	$(CXX) -c "$<" $(CXXFLAGS)

ofxsInteract.o: $(SUPPORT_LIB)/ofxsInteract.cpp
	$(CXX) -c "$<" $(CXXFLAGS)

ofxsLog.o: $(SUPPORT_LIB)/ofxsLog.cpp
	$(CXX) -c "$<" $(CXXFLAGS)

ofxsMultiThread.o: $(SUPPORT_LIB)/ofxsMultiThread.cpp
	$(CXX) -c "$<" $(CXXFLAGS)

ofxsParams.o: $(SUPPORT_LIB)/ofxsParams.cpp
	$(CXX) -c "$<" $(CXXFLAGS)

ofxsProperty.o: $(SUPPORT_LIB)/ofxsProperty.cpp
	$(CXX) -c "$<" $(CXXFLAGS)

ofxsPropertyValidation.o: $(SUPPORT_LIB)/ofxsPropertyValidation.cpp
	$(CXX) -c "$<" $(CXXFLAGS)

.PHONY: clean install install-resolve-user installer-pkg

clean:
	rm -f *.o *.ofx
	rm -fr "$(PLUGIN_NAME).ofx.bundle"

install: $(PLUGIN_NAME).ofx
	cp -fr "$(PLUGIN_NAME).ofx.bundle" /Library/OFX/Plugins

# Same OFX path Resolve uses; no sudo (installs for your macOS user only).
install-resolve-user: $(PLUGIN_NAME).ofx
	mkdir -p "$(HOME)/Library/OFX/Plugins"
	cp -fr "$(PLUGIN_NAME).ofx.bundle" "$(HOME)/Library/OFX/Plugins"

# macOS .pkg for /Library/OFX/Plugins (requires admin when running the installer).
installer-pkg:
	$(SHELL) installer/build-pkg.sh
