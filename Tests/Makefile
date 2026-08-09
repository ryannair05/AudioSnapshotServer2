CXX ?= clang++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined

.PHONY: test clean

test: ProtocolTests DSPTests PacingTests SourceTokenTests ActivityGateTests
	./ProtocolTests
	./DSPTests
	./PacingTests
	./SourceTokenTests
	./ActivityGateTests

ProtocolTests: ProtocolTests.cpp ../MSHFProtocol.h
	$(CXX) $(CXXFLAGS) ProtocolTests.cpp -o $@

DSPTests: DSPTests.cpp ../FeatureDSP.h
	$(CXX) $(CXXFLAGS) -framework Accelerate DSPTests.cpp -o $@

PacingTests: PacingTests.cpp ../FeaturePacing.h
	$(CXX) $(CXXFLAGS) PacingTests.cpp -o $@

SourceTokenTests: SourceTokenTests.cpp ../ActiveSourceToken.h
	$(CXX) $(CXXFLAGS) SourceTokenTests.cpp -o $@

ActivityGateTests: ActivityGateTests.cpp ../AudioActivityGate.h
	$(CXX) $(CXXFLAGS) ActivityGateTests.cpp -o $@

clean:
	rm -f ProtocolTests DSPTests PacingTests SourceTokenTests ActivityGateTests
