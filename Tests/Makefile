CXX ?= clang++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined
DEVICE_CXX ?= xcrun --sdk iphoneos clang++
DEVICE_CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Werror -arch arm64 -miphoneos-version-min=15.0

.PHONY: test bench device-probe clean

test: ProtocolTests DSPTests PacingTests SourceTokenTests ActivityGateTests CaptureTests DeliveryTests TapTests
	./ProtocolTests
	./DSPTests
	./PacingTests
	./SourceTokenTests
	./ActivityGateTests
	./CaptureTests
	./DeliveryTests
	./TapTests

ProtocolTests: ProtocolTests.cpp ../MSHFProtocol.h ../RequestPolicy.h
	$(CXX) $(CXXFLAGS) ProtocolTests.cpp -o $@

DSPTests: DSPTests.cpp ../FeatureDSP.h
	$(CXX) $(CXXFLAGS) -framework Accelerate DSPTests.cpp -o $@

PacingTests: PacingTests.cpp ../FeaturePacing.h
	$(CXX) $(CXXFLAGS) PacingTests.cpp -o $@

SourceTokenTests: SourceTokenTests.cpp ../ActiveSourceToken.h ../LifecyclePolicy.h
	$(CXX) $(CXXFLAGS) SourceTokenTests.cpp -o $@

ActivityGateTests: ActivityGateTests.cpp ../AudioActivityGate.h
	$(CXX) $(CXXFLAGS) -framework Accelerate ActivityGateTests.cpp -o $@

ENGINE = ../CaptureEngine.cpp ../FeatureAnalyzer.cpp ../FeatureServer.cpp ../ProcessTapSource.cpp

CaptureTests: CaptureTests.cpp $(ENGINE) $(wildcard ../*.h)
	$(CXX) $(CXXFLAGS) -fblocks CaptureTests.cpp $(ENGINE) -framework Accelerate -framework AudioToolbox -framework CoreFoundation -lobjc -o $@

DeliveryTests: DeliveryTests.cpp $(ENGINE) $(wildcard ../*.h)
	$(CXX) $(CXXFLAGS) -fblocks DeliveryTests.cpp $(ENGINE) -framework Accelerate -framework AudioToolbox -framework CoreFoundation -lobjc -o $@

TapTests: TapTests.mm $(ENGINE) $(wildcard ../*.h)
	$(CXX) $(CXXFLAGS) -Wno-unused-parameter -fblocks TapTests.mm $(ENGINE) -framework Accelerate -framework AudioToolbox -framework Foundation -o $@

bench: Benchmark
	./Benchmark

Benchmark: Benchmark.cpp $(ENGINE) $(wildcard ../*.h)
	$(CXX) -std=c++17 -O3 -fblocks Benchmark.cpp $(ENGINE) -framework Accelerate -framework AudioToolbox -framework CoreFoundation -lobjc -o $@

device-probe: DeviceProbe

DeviceProbe: DeviceProbe.cpp ../MSHFProtocol.h
	$(DEVICE_CXX) $(DEVICE_CXXFLAGS) DeviceProbe.cpp -o $@

clean:
	rm -f ProtocolTests DSPTests PacingTests SourceTokenTests ActivityGateTests CaptureTests DeliveryTests TapTests DeviceProbe Benchmark
