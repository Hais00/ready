# SPDX-License-Identifier: GPL-3.0-only
# Run only inside a private development tree created by lab init.
SHELL = /bin/sh
CC = /usr/bin/clang
OBJ = Build/objects
TELEMETRY = $(if $(wildcard Sources/ReadyTelemetry/ReadyTelemetry.c),Sources/ReadyTelemetry,../../Sources/ReadyTelemetry)
CFLAGS = -arch arm64 -fblocks -std=gnu11 -O2 -mmacosx-version-min=14.0 -Wno-deprecated-declarations -I NativeEmbedding -I Sources/ReadyHostedView/include -MMD -MP
LIBS = -framework Cocoa -framework Metal -framework MetalPerformanceShaders -framework QuartzCore -framework IOSurface -framework CoreGraphics
CORE = $(OBJ)/ReadyNativeMetal.o $(OBJ)/ReadyNativeTransport.o $(OBJ)/ReadyNativeShare.o $(OBJ)/ReadyNativeTrack.o
SHIM = Build/libReadyHostedGame.dylib
.PHONY: shim test cpu timer-test host-test titles
shim: $(SHIM)
cpu: Build/replay
test: Build/commands Build/local-transport Build/local-abi
timer-test:
	/usr/bin/env python3 -B test_timer.py
Build:
	@mkdir -p $@
$(OBJ): | Build
	@mkdir -p $@
$(OBJ)/%.o: NativeEmbedding/%.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
$(OBJ)/%.o: NativeEmbedding/%.c Makefile | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@
$(OBJ)/stub.o: Tests/NativeBench/CommandTests.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -Dmain=recording_main -c $< -o $@
$(OBJ)/replay.o: Replay.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
$(OBJ)/commands.o: Tests/NativeBench/CommandTests.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
Build/commands: $(OBJ)/commands.o $(OBJ)/ReadyNativeMetal.o
	$(CC) -arch arm64 $(LIBS) $^ -o $@
	@printf MTLB > Build/default.metallib
$(OBJ)/encode.o: Tests/NativeBench/Encode.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@
Build/encode: $(OBJ)/encode.o $(OBJ)/stub.o $(OBJ)/ReadyNativeMetal.o
	$(CC) -arch arm64 $(LIBS) $^ -o $@
	@printf MTLB > Build/default.metallib
Build/replay: $(OBJ)/replay.o $(OBJ)/stub.o $(OBJ)/ReadyNativeMetal.o
	$(CC) -arch arm64 $(LIBS) $^ -o $@
Build/timer: Timer.c Makefile | Build
	$(CC) -arch arm64 -O2 -Wall -Wextra -Werror $< -o $@
Build/sensors: Sensors.c $(TELEMETRY)/ReadyTelemetry.c $(TELEMETRY)/include/ReadyTelemetry.h Makefile | Build
	$(CC) -arch arm64 -O2 -std=gnu17 -Wall -Wextra -Werror -I $(TELEMETRY)/include $< $(TELEMETRY)/ReadyTelemetry.c -o $@
Build/timer-sim: TimerSimulation.c Makefile | Build
	$(CC) -arch arm64 -O2 -Wall -Wextra -Werror $< -o $@
# The stamp first: its constructor reads the environment that the shim then takes away.
$(SHIM): $(OBJ)/Stamp.o $(OBJ)/ReadyHostedGameShim.o $(CORE)
	$(CC) -arch arm64 -dynamiclib -install_name @rpath/libReadyHostedGame.dylib $(LIBS) $^ -o $@.next
	@codesign --remove-signature $@.next && codesign --sign - --timestamp=none $@.next
	/usr/bin/codesign --verify --strict $@.next
	@mv -f $@.next $@
$(OBJ)/Stamp.o: Stamp.c Makefile | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@
$(OBJ)/heap.o: Tests/NativeBench/Heap.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
Build/Heap.metallib: Tests/NativeBench/Heap.metal Makefile | $(OBJ)
	xcrun metal -std=metal3.0 -O2 -c $< -o $(OBJ)/Heap.air
	xcrun metallib $(OBJ)/Heap.air -o $@
Build/heap: $(OBJ)/heap.o $(CORE) | Build/Heap.metallib
	$(CC) -arch arm64 $(LIBS) $^ -o $@
$(OBJ)/pins.o: Tests/NativeBench/Pins.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@
Build/Pins.metallib: Tests/NativeBench/Pins.metal Makefile | $(OBJ)
	xcrun metal -std=metal3.0 -O2 -Wall -Wextra -Werror -c $< -o $(OBJ)/Pins.air
	xcrun metallib $(OBJ)/Pins.air -o $@
Build/pins: $(OBJ)/pins.o $(CORE) | Build/Pins.metallib
	$(CC) -arch arm64 $(LIBS) $^ -o $@
# The same with the thread sanitizer in the client, its sources built together.
Build/pins-tsan: Tests/NativeBench/Pins.m $(patsubst $(OBJ)/%.o,NativeEmbedding/%.m,$(OBJ)/ReadyNativeMetal.o) NativeEmbedding/ReadyNativeTransport.c NativeEmbedding/ReadyNativeShare.c NativeEmbedding/ReadyNativeTrack.c Makefile | Build/Pins.metallib
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -g -fsanitize=thread -fobjc-arc $(LIBS) $(filter %.m %.c,$^) -o $@
$(OBJ)/transport-test.o: Tests/NativeBench/Transport.c Makefile | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@
Build/transport: $(OBJ)/transport-test.o $(OBJ)/ReadyNativeTransport.o $(OBJ)/ReadyNativeShare.o
	$(CC) -arch arm64 $^ -o $@
$(OBJ)/local-transport-test.o: Tests/NativeBench/LocalTransport.c NativeEmbedding/ReadyNativeLocal.h Makefile | $(OBJ)
	$(CC) $(CFLAGS) -Wall -Wextra -Werror -UNDEBUG -c $< -o $@
Build/local-transport: $(OBJ)/local-transport-test.o $(OBJ)/ReadyNativeTransport.o $(OBJ)/ReadyNativeShare.o $(OBJ)/ReadyNativeTrack.o
	$(CC) -arch arm64 $^ -o $@
Build/local-abi: LocalABI.c Makefile | Build
	$(CC) -arch arm64 -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@
$(OBJ)/descriptors.o: Tests/NativeBench/Descriptors.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@
Build/Descriptors.metallib: Tests/NativeBench/Descriptors.metal Makefile | $(OBJ)
	xcrun metal -std=metal3.0 -O2 -Wall -Wextra -Werror -c $< -o $(OBJ)/Descriptors.air
	xcrun metallib $(OBJ)/Descriptors.air -o $@
Build/descriptors: $(OBJ)/descriptors.o $(CORE) | Build/Descriptors.metallib
	$(CC) -arch arm64 $(LIBS) $^ -o $@
$(OBJ)/flow.o: Tests/NativeBench/Flow.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@
Build/Flow.metallib: Tests/NativeBench/Flow.metal Makefile | $(OBJ)
	xcrun metal -std=metal3.0 -O2 -Wall -Wextra -Werror -c $< -o $(OBJ)/Flow.air
	xcrun metallib $(OBJ)/Flow.air -o $@
Build/flow: $(OBJ)/flow.o $(CORE) | Build/Flow.metallib
	$(CC) -arch arm64 $(LIBS) $^ -o $@
$(OBJ)/syncmemory.o: Tests/NativeBench/SyncMemory.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@
Build/SyncMemory.metallib: Tests/NativeBench/SyncMemory.metal Makefile | $(OBJ)
	xcrun metal -std=metal3.0 -O2 -Wall -Wextra -Werror -c $< -o $(OBJ)/SyncMemory.air
	xcrun metallib $(OBJ)/SyncMemory.air -o $@
Build/syncmemory: $(OBJ)/syncmemory.o $(CORE) | Build/SyncMemory.metallib
	$(CC) -arch arm64 $(LIBS) $^ -o $@
$(OBJ)/depth.o: Tests/NativeBench/Depth.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@
Build/Depth.metallib: Tests/NativeBench/Depth.metal Makefile | $(OBJ)
	xcrun metal -std=metal3.0 -O2 -Wall -Wextra -Werror -c $< -o $(OBJ)/Depth.air
	xcrun metallib $(OBJ)/Depth.air -o $@
Build/depth: $(OBJ)/depth.o $(CORE) | Build/Depth.metallib
	$(CC) -arch arm64 $(LIBS) $^ -o $@
$(OBJ)/crossings.o: Tests/NativeBench/Crossings.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@
Build/Crossings.metallib: Tests/NativeBench/Crossings.metal Makefile | $(OBJ)
	xcrun metal -std=metal3.0 -O2 -Wall -Wextra -Werror -c $< -o $(OBJ)/Crossings.air
	xcrun metallib $(OBJ)/Crossings.air -o $@
Build/crossings: $(OBJ)/crossings.o $(CORE) | Build/Crossings.metallib
	$(CC) -arch arm64 $(LIBS) $^ -o $@
$(OBJ)/pulldiff.o: Tests/NativeBench/PullDiff.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@
Build/PullDiff.metallib: Tests/NativeBench/PullDiff.metal Makefile | $(OBJ)
	xcrun metal -std=metal3.0 -O2 -Wall -Wextra -Werror -c $< -o $(OBJ)/PullDiff.air
	xcrun metallib $(OBJ)/PullDiff.air -o $@
Build/pulldiff: $(OBJ)/pulldiff.o $(CORE) | Build/PullDiff.metallib
	$(CC) -arch arm64 $(LIBS) $^ -o $@
# The tracker's test injects it as a library, as the shim is injected.
$(OBJ)/track-test.o: Tests/NativeBench/Track.c Makefile | $(OBJ)
	$(CC) $(CFLAGS) -Wall -Wextra -Werror -c $< -o $@
Build/libReadyTrack.dylib: $(OBJ)/ReadyNativeTrack.o
	$(CC) -arch arm64 -dynamiclib -install_name @rpath/libReadyTrack.dylib $^ -o $@
Build/track: $(OBJ)/track-test.o Build/libReadyTrack.dylib
	$(CC) -arch arm64 $^ -Wl,-rpath,@executable_path -o $@
# The shim's wait for Ready's replies. The host's side of it is kept with its patch.
Build/reply-wait: Tests/NativeBench/ReplyWait.c NativeEmbedding/ReadyHostedReplyWait.h Makefile | $(OBJ)
	$(CC) -arch arm64 -std=gnu11 -O2 -Wall -Wextra -Werror -I NativeEmbedding $< -o $@
host-test: Build/reply-wait
	Build/reply-wait
# Test titles: ordinary programs built as a game is, with the current SDK and the hardened runtime. They
# are built against stand-ins of Ready's headers and link nothing of Ready.
PROBE = Tests/NativeBench/TitleProbe
TITLES = Flow Descriptors Heap Window
TITLEFLAGS = -arch arm64 -fobjc-arc -fblocks -std=gnu11 -O2 -mmacosx-version-min=15.5 -Wall -Wextra -Werror -Wno-deprecated-declarations -I $(PROBE)/include -I $(PROBE)
titles: $(TITLES:%=Build/Titles/%.sealed)
.SECONDARY: $(TITLES:%=$(OBJ)/title-%)
Build/Titles: | Build
	@mkdir -p $@
$(OBJ)/title-%: $(PROBE)/%.m $(PROBE)/Title.h $(PROBE)/Picture.h $(wildcard $(PROBE)/include/*.h) Makefile | $(OBJ)
	$(CC) $(TITLEFLAGS) -MMD -MP -MF $@.d -framework Cocoa -framework Metal -framework QuartzCore $< -o $@
	@! nm $@ | grep -E ' _?(RNM|RNV|RHG|ready_native)' || { echo '$@ has a symbol of Ready' >&2; exit 1; }
Build/Titles/%.sealed: $(OBJ)/title-% Build/%.metallib $(PROBE)/Info.plist $(PROBE)/Title.entitlements Makefile | Build/Titles
	@rm -rf Build/Titles/.$*.next Build/Titles/ReadyTitle$*.app
	@mkdir -p Build/Titles/.$*.next/Contents/MacOS Build/Titles/.$*.next/Contents/Resources
	@sed 's/@NAME@/$*/g' $(PROBE)/Info.plist > Build/Titles/.$*.next/Contents/Info.plist
	@cp $< Build/Titles/.$*.next/Contents/MacOS/ReadyTitle$*
	@cp Build/$*.metallib Build/Titles/.$*.next/Contents/Resources/$*.metallib
	@mv Build/Titles/.$*.next Build/Titles/ReadyTitle$*.app
	@codesign --remove-signature Build/Titles/ReadyTitle$*.app
	/usr/bin/codesign --sign - --timestamp=none --options runtime --entitlements $(PROBE)/Title.entitlements Build/Titles/ReadyTitle$*.app
	/usr/bin/codesign --verify --strict Build/Titles/ReadyTitle$*.app
	@touch $@
Build/Window.metallib: $(PROBE)/Window.metal $(PROBE)/Picture.h Makefile | $(OBJ)
	xcrun metal -std=metal3.0 -O2 -Wall -Wextra -Werror -c $< -o $(OBJ)/Window.air
	xcrun metallib $(OBJ)/Window.air -o $@
# The hidden host that starts a title with the injected library. It decodes with the app's own library.
HOSTED = Sources/ReadyHostedView
$(OBJ)/hosted-view.o: $(HOSTED)/ReadyHostedView.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -DRHG_NATIVE_HOST_FIXTURE=1 -c $< -o $@
$(OBJ)/title-keeper.o: $(PROBE)/Keeper.m Makefile | $(OBJ)
	$(CC) $(CFLAGS) -fobjc-arc -Wall -Wextra -Werror -I $(PROBE) -c $< -o $@
Build/title-keeper: $(OBJ)/title-keeper.o $(OBJ)/hosted-view.o
	$(CC) -arch arm64 $(LIBS) -lbsm $^ -o $@
Build/processes: Processes.c Makefile | Build
	$(CC) -arch arm64 -std=gnu17 -O2 -Wall -Wextra -Werror $< -o $@
-include $(wildcard $(OBJ)/*.d)
