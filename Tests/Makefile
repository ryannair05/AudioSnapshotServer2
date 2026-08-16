CXX ?= clang++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined
DEVICE_CXX ?= xcrun --sdk iphoneos clang++
DEVICE_CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Werror -arch arm64 -miphoneos-version-min=15.0

.PHONY: test device-probe clean

test: ProtocolTests DSPTests PacingTests SourceTokenTests ActivityGateTests
	./ProtocolTests
	./DSPTests
	./PacingTests
	./SourceTokenTests
	./ActivityGateTests

ProtocolTests: ProtocolTests.cpp ../MSHFProtocol.h ../RequestPolicy.h
	$(CXX) $(CXXFLAGS) ProtocolTests.cpp -o $@

DSPTests: DSPTests.cpp ../FeatureDSP.h
	$(CXX) $(CXXFLAGS) -framework Accelerate DSPTests.cpp -o $@

PacingTests: PacingTests.cpp ../FeaturePacing.h
	$(CXX) $(CXXFLAGS) PacingTests.cpp -o $@

SourceTokenTests: SourceTokenTests.cpp ../ActiveSourceToken.h ../LifecyclePolicy.h
	$(CXX) $(CXXFLAGS) SourceTokenTests.cpp -o $@

ActivityGateTests: ActivityGateTests.cpp ../AudioActivityGate.h
	$(CXX) $(CXXFLAGS) ActivityGateTests.cpp -o $@

device-probe: DeviceProbe

DeviceProbe: DeviceProbe.cpp ../MSHFProtocol.h
	$(DEVICE_CXX) $(DEVICE_CXXFLAGS) DeviceProbe.cpp -o $@

clean:
	rm -f ProtocolTests DSPTests PacingTests SourceTokenTests ActivityGateTests DeviceProbe
