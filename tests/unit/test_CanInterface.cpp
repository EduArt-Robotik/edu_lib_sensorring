#include <catch2/catch_test_macros.hpp>

#include "interface/can/CanInterface.hpp"

namespace {

class SilentCanInterface : public eduart::sensorring::com::CanInterface {
public:
  SilentCanInterface()
      : CanInterface(eduart::sensorring::com::ComInterfaceID{}) {}

  bool send(eduart::sensorring::com::ComEndpoint, std::uint8_t, const std::vector<std::uint8_t>&) override {
    return true;
  }
  bool openInterface() override { return true; }
  bool closeInterface() override { return true; }
  bool repairInterface() override { return true; }

protected:
  bool listener() override { return true; }
};

} // namespace

TEST_CASE("CAN configuration reports missing parameter responses", "[CanInterface]") {
  SilentCanInterface interface;
  bool brs = false;

  CHECK_FALSE(interface.getBrs(brs));
  CHECK_FALSE(interface.setDataRate(0));
  CHECK_FALSE(interface.setDataSamplePoint(0.0f));
  CHECK_FALSE(interface.configure());
}
