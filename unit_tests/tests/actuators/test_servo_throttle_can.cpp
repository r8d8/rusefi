/**
 * @file test_servo_throttle_can.cpp
 *
 * Servo throttle request from the hybrid controller's HCU_ENGINE_CMD CAN frame
 * (servo_throttle_can.h): frame validation, freshness and hold-on-loss, governor target and
 * GOV_ON, and the RUN = 0 engine stop.
 */

#include "pch.h"

#include "pwm_input_tps.h"
#include "servo_throttle.h"
#include "servo_throttle_can.h"

#include <algorithm>
#include <string_view>

namespace {

ServoThrottle& servo() {
	return *engine->module<ServoThrottle>();
}

HcuEngineCommandListener& listener() {
	return getHcuEngineCommandListener();
}

struct HcuCmd {
	bool run = true;
	bool governorOn = true;
	uint16_t targetRpm = 0;
	// 0.01 %/bit
	uint16_t feedForward = 0;
	uint8_t version = HCU_ENGINE_CMD_VERSION;
};

// RUN = 1
HcuCmd runCmd(uint16_t feedForward, uint16_t targetRpm = 0, bool governorOn = true) {
	HcuCmd cmd;
	cmd.feedForward = feedForward;
	cmd.targetRpm = targetRpm;
	cmd.governorOn = governorOn;
	return cmd;
}

// RUN = 0
HcuCmd stopCmd(uint16_t feedForward) {
	HcuCmd cmd = runCmd(feedForward);
	cmd.run = false;
	return cmd;
}

CANRxFrame makeFrame(const HcuCmd& cmd, uint8_t counter) {
	CANRxFrame frame{};
	frame.IDE = CAN_IDE_STD;
	frame.RTR = CAN_RTR_DATA;
	frame.SID = HCU_ENGINE_CMD_DEFAULT_ID;
	frame.DLC = 8;
	frame.data8[0] = (cmd.run ? 0x01 : 0) | (cmd.governorOn ? 0x02 : 0);
	frame.data8[1] = (counter & 0x0F) | (cmd.version << 4);
	frame.data8[2] = cmd.targetRpm >> 8;
	frame.data8[3] = cmd.targetRpm & 0xFF;
	frame.data8[4] = cmd.feedForward >> 8;
	frame.data8[5] = cmd.feedForward & 0xFF;
	frame.data8[6] = 0;
	frame.data8[7] = hcuEngineCmdCrc(frame.data8, 7);
	return frame;
}

void receive(const CANRxFrame& frame) {
	listener().processFrame(/*busIndex*/0, frame, getTimeNowNt());
}

HcuCommandState lastCommand(HcuEngineCommand& command) {
	return listener().get(command, getTimeNowNt());
}

} // namespace

class ServoThrottleCan : public ::testing::Test {
protected:
	EngineTestHelper eth{engine_type_e::TEST_ENGINE};
	uint8_t counter = 0;

	void SetUp() override {
		engineConfiguration->servoThrottlePin = Gpio::B8;
		engineConfiguration->servoThrottleRequestSource = ServoThrottleRequestSource::Can;
		engineConfiguration->servoThrottleCanId = HCU_ENGINE_CMD_DEFAULT_ID;
		engineConfiguration->engineShutDownPeriod = 3;

		engineConfiguration->servoGovernorEnabled = true;
		engineConfiguration->servoGovernorTargetRpm = 6000;
		engineConfiguration->servoGovernorEngageWindow = 300;
		engineConfiguration->servoGovernorMinRequest = 10;
		engineConfiguration->servoGovernorPid.pFactor = 0.01f;
		engineConfiguration->servoGovernorPid.iFactor = 0.02f;
		engineConfiguration->servoGovernorPid.dFactor = 0;
		engineConfiguration->servoGovernorPid.offset = 0;
		engineConfiguration->servoGovernorPid.minValue = -20;
		engineConfiguration->servoGovernorPid.maxValue = 20;

		listener().reset();
		servo().reset();
	}

	void TearDown() override {
		listener().reset();
		Sensor::resetMockValue(SensorType::Rpm);
	}

	// A valid frame with the next counter value
	void send(const HcuCmd& cmd) {
		receive(makeFrame(cmd, counter++));
	}

	bool isEngineStopRequested() {
		return getLimpManager()->shutdownController.isEngineStop(getTimeNowNt());
	}
};

// ---- Frame validation ----

TEST(ServoThrottleCanCrc, checkValue) {
	// CRC-8/SAE-J1850 check value
	const uint8_t check[] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };
	EXPECT_EQ(0x4B, hcuEngineCmdCrc(check, sizeof(check)));
}

TEST_F(ServoThrottleCan, validFrameSetsCommand) {
	HcuEngineCommand command;
	EXPECT_EQ(HcuCommandState::None, lastCommand(command));

	send(runCmd(4250, 6200, true));

	EXPECT_EQ(HcuCommandState::Fresh, lastCommand(command));
	EXPECT_NEAR(42.5, command.feedForward, EPS4D);
	EXPECT_EQ(6200, command.targetRpm);
	EXPECT_TRUE(command.governorOn);

	send(runCmd(10000, 0, false));
	EXPECT_EQ(HcuCommandState::Fresh, lastCommand(command));
	EXPECT_NEAR(100, command.feedForward, EPS4D);
	EXPECT_EQ(0, command.targetRpm);
	EXPECT_FALSE(command.governorOn);
}

TEST_F(ServoThrottleCan, invalidFramesAreRejected) {
	send(runCmd(3000));
	HcuEngineCommand command;
	ASSERT_EQ(HcuCommandState::Fresh, lastCommand(command));
	ASSERT_NEAR(30, command.feedForward, EPS4D);

	auto expectStillThirtyPercent = [](const char* what) {
		HcuEngineCommand held;
		lastCommand(held);
		EXPECT_NEAR(30, held.feedForward, EPS4D) << what;
	};

	const HcuCmd eighty = runCmd(8000);

	auto badCrc = makeFrame(eighty, counter++);
	badCrc.data8[7] ^= 0x01;
	receive(badCrc);
	expectStillThirtyPercent("bad CRC");

	auto shortFrame = makeFrame(eighty, counter++);
	shortFrame.DLC = 7;
	receive(shortFrame);
	expectStillThirtyPercent("DLC 7");

	HcuCmd version2 = runCmd(8000);
	version2.version = 2;
	receive(makeFrame(version2, counter++));
	expectStillThirtyPercent("VERSION 2");

	receive(makeFrame(runCmd(10001), counter++));
	expectStillThirtyPercent("FF above 100%");

	auto extended = makeFrame(eighty, counter++);
	extended.IDE = CAN_IDE_EXT;
	extended.EID = HCU_ENGINE_CMD_DEFAULT_ID;
	receive(extended);
	expectStillThirtyPercent("29-bit ID");

	auto otherId = makeFrame(eighty, counter++);
	otherId.SID = HCU_ENGINE_CMD_DEFAULT_ID + 1;
	receive(otherId);
	expectStillThirtyPercent("other ID");

	// Valid again
	send(eighty);
	lastCommand(command);
	EXPECT_NEAR(80, command.feedForward, EPS4D);
}

TEST_F(ServoThrottleCan, repeatedCounterIsNotCounted) {
	receive(makeFrame(runCmd(3000), 5));
	// A stuck sender: same counter, whatever the content
	receive(makeFrame(runCmd(8000), 5));
	HcuEngineCommand command;
	lastCommand(command);
	EXPECT_NEAR(30, command.feedForward, EPS4D);

	receive(makeFrame(runCmd(8000), 6));
	lastCommand(command);
	EXPECT_NEAR(80, command.feedForward, EPS4D);

	// A repeated frame does not keep the command fresh either
	eth.moveTimeForwardMs(60);
	receive(makeFrame(runCmd(8000), 6));
	eth.moveTimeForwardMs(60);
	EXPECT_EQ(HcuCommandState::Held, lastCommand(command));
}

TEST_F(ServoThrottleCan, configuredIdAndSource) {
	engineConfiguration->servoThrottleCanId = 0x123;

	receive(makeFrame(runCmd(3000), counter++));
	HcuEngineCommand command;
	EXPECT_EQ(HcuCommandState::None, lastCommand(command));

	auto frame = makeFrame(runCmd(3000), counter++);
	frame.SID = 0x123;
	receive(frame);
	EXPECT_EQ(HcuCommandState::Fresh, lastCommand(command));

	// 0 reads as the default ID
	listener().reset();
	engineConfiguration->servoThrottleCanId = 0;
	send(runCmd(3000));
	EXPECT_EQ(HcuCommandState::Fresh, lastCommand(command));

	// PWM request source: frames are ignored
	listener().reset();
	engineConfiguration->servoThrottleRequestSource = ServoThrottleRequestSource::PwmInput;
	send(runCmd(3000));
	EXPECT_EQ(HcuCommandState::None, lastCommand(command));
}

// ---- Servo throttle with the CAN request ----

TEST_F(ServoThrottleCan, closedBeforeFirstFrame) {
	Sensor::setMockValue(SensorType::Rpm, 0);
	servo().onFastCallback();

	EXPECT_FALSE(servo().isRequestValid());
	EXPECT_NEAR(0, servo().getCommandPercent(), EPS4D);
	EXPECT_NEAR(1000, servo().getCommandPulseUs(), EPS4D);
	EXPECT_EQ((uint8_t)HcuCommandState::None, engine->outputChannels.servoThrottleCanCommand);
}

TEST_F(ServoThrottleCan, governorOffIsPassthrough) {
	Sensor::setMockValue(SensorType::Rpm, 5900);
	send(runCmd(4000, 6000, false));
	servo().onFastCallback();

	EXPECT_TRUE(servo().isRequestValid());
	EXPECT_EQ(ServoGovernorState::Passthrough, servo().getState());
	EXPECT_NEAR(40, servo().getCommandPercent(), EPS4D);
	EXPECT_EQ((uint8_t)HcuCommandState::Fresh, engine->outputChannels.servoThrottleCanCommand);
}

TEST_F(ServoThrottleCan, governorNeedsTheConfigurationToo) {
	engineConfiguration->servoGovernorEnabled = false;
	Sensor::setMockValue(SensorType::Rpm, 5900);
	send(runCmd(4000, 6000, true));
	servo().onFastCallback();

	EXPECT_EQ(ServoGovernorState::Passthrough, servo().getState());
	EXPECT_NEAR(40, servo().getCommandPercent(), EPS4D);
}

TEST_F(ServoThrottleCan, governsOnTheFrameTarget) {
	// 4800 RPM is inside the engage window of the frame's 5000, far below the configured 6000
	Sensor::setMockValue(SensorType::Rpm, 4800);
	send(runCmd(5000, 5000, true));
	servo().onFastCallback();

	EXPECT_EQ(ServoGovernorState::Governing, servo().getState());
	// First step: P = 0.01 * 200 = 2%, I = 0.02 * 0.005 * 200 = 0.02%
	EXPECT_NEAR(2.02, servo().getTrim(), 1e-3);
	EXPECT_NEAR(52.02, servo().getCommandPercent(), 1e-3);
}

TEST_F(ServoThrottleCan, zeroTargetUsesConfiguredTarget) {
	// 5800 RPM: inside the engage window of the configured 6000
	Sensor::setMockValue(SensorType::Rpm, 5800);
	send(runCmd(5000, 0, true));
	servo().onFastCallback();

	EXPECT_EQ(ServoGovernorState::Governing, servo().getState());
	EXPECT_NEAR(2.02, servo().getTrim(), 1e-3);
}

TEST_F(ServoThrottleCan, lostCommandHoldsAndKeepsGoverning) {
	Sensor::setMockValue(SensorType::Rpm, 4950);
	send(runCmd(5000, 5000, true));
	servo().onFastCallback();
	ASSERT_EQ(ServoGovernorState::Governing, servo().getState());

	// Still fresh just under the timeout
	eth.moveTimeForwardMs(PWM_INPUT_TPS_TIMEOUT_MS - 1);
	servo().onFastCallback();
	EXPECT_TRUE(servo().isRequestValid());

	// Link lost: last feed-forward, target and GOV_ON held, the governor keeps holding speed
	eth.moveTimeForwardMs(50);
	Sensor::setMockValue(SensorType::Rpm, 4800);
	servo().onFastCallback();
	EXPECT_FALSE(servo().isRequestValid());
	EXPECT_EQ(ServoGovernorState::Governing, servo().getState());
	EXPECT_NEAR(50, engine->outputChannels.servoThrottleRequest, 0.1);
	// Underspeed against the held 5000 RPM target: positive trim on the held 50%
	EXPECT_GT(servo().getCommandPercent(), 51);
	EXPECT_EQ((uint8_t)HcuCommandState::Held, engine->outputChannels.servoThrottleCanCommand);

	// A lost command never stops the engine
	eth.moveTimeForwardMs(5000);
	servo().onFastCallback();
	EXPECT_EQ(ServoGovernorState::Governing, servo().getState());
	EXPECT_FALSE(isEngineStopRequested());

	// Back on the next frame
	send(runCmd(3000, 5000, false));
	servo().onFastCallback();
	EXPECT_TRUE(servo().isRequestValid());
	EXPECT_EQ(ServoGovernorState::Passthrough, servo().getState());
	EXPECT_NEAR(30, servo().getCommandPercent(), EPS4D);
}

// A command lost in the run-up, before the engine has reached the governor's engage window, drops
// to servoThrottleLostRequestIdle. Holding the last part throttle - as it did - kept the engine, and
// the rotor behind its clutch, at whatever speed they had reached for as long as the link stayed
// lost. On the stage 1.1 helicopter that can be a rotor resonance (clearwater HZ-39: the stiff
// in-plane head's lag mode crosses 3/rev and 2/rev at ~480 and ~730 rotor rpm, so the run-up must
// not dwell there).
TEST_F(ServoThrottleCan, lostCommandInRunUpDropsToIdle) {
	engineConfiguration->servoThrottleLostRequestIdle = 12;
	Sensor::setMockValue(SensorType::Rpm, 4000);
	send(runCmd(3000, 6000, true));
	servo().onFastCallback();
	ASSERT_EQ(ServoGovernorState::Following, servo().getState());

	eth.moveTimeForwardMs(PWM_INPUT_TPS_TIMEOUT_MS + 50);
	servo().onFastCallback();
	EXPECT_FALSE(servo().isRequestValid());
	EXPECT_EQ((uint8_t)HcuCommandState::Held, engine->outputChannels.servoThrottleCanCommand);
	EXPECT_NEAR(12, servo().getCommandPercent(), EPS4D) << "idle, not the run-up's part throttle";

	eth.moveTimeForwardMs(5000);
	servo().onFastCallback();
	EXPECT_NEAR(12, servo().getCommandPercent(), EPS4D) << "still idle";
	// A lost command still never stops the engine
	EXPECT_FALSE(isEngineStopRequested());

	// The link back: the request again
	send(runCmd(3500, 6000, true));
	servo().onFastCallback();
	EXPECT_TRUE(servo().isRequestValid());
	EXPECT_NEAR(35, servo().getCommandPercent(), EPS4D);
}

// FF_HELD (byte 0 bit 2): the hybrid controller holds its feed-forward, the autopilot's being
// lost. The frame is fresh but its feed-forward is not live, so the governor gets the whole
// throttle range. As a reserved bit it was ignored, and a load rise meanwhile was met with at most
// +20 % around the held 47 % (clearwater HZ-41).
TEST_F(ServoThrottleCan, heldFeedForwardGovernsWithTheWholeThrottleRange) {
	auto sendHeld = [&](uint16_t feedForward) {
		auto frame = makeFrame(runCmd(feedForward, 6000, true), counter++);
		frame.data8[0] |= 0x04;
		frame.data8[7] = hcuEngineCmdCrc(frame.data8, 7);
		receive(frame);
	};

	Sensor::setMockValue(SensorType::Rpm, 6000);
	sendHeld(4700);
	servo().onFastCallback();
	ASSERT_TRUE(servo().isRequestValid());
	ASSERT_EQ(ServoGovernorState::Governing, servo().getState());
	EXPECT_FALSE(servo().isFeedForwardLive());

	Sensor::setMockValue(SensorType::Rpm, 4000);
	for (int i = 0; i < 2000; i++) {
		sendHeld(4700);
		servo().onFastCallback();
	}
	EXPECT_TRUE(servo().isRequestValid());
	EXPECT_NEAR(53, servo().getTrim(), EPS4D);
	EXPECT_NEAR(100, servo().getCommandPercent(), EPS4D) << "the governor alone, up to full throttle";

	// The controller's feed-forward live again (FF_HELD clear): the trim restarts from zero
	Sensor::setMockValue(SensorType::Rpm, 6000);
	send(runCmd(7800, 6000, true));
	servo().onFastCallback();
	EXPECT_TRUE(servo().isFeedForwardLive());
	EXPECT_NEAR(78, servo().getCommandPercent(), EPS4D);
}

TEST_F(ServoThrottleCan, heldBitIsDecoded) {
	send(runCmd(4700, 6000, true));
	HcuEngineCommand command;
	lastCommand(command);
	EXPECT_FALSE(command.feedForwardHeld);

	auto frame = makeFrame(runCmd(4700, 6000, true), counter++);
	frame.data8[0] |= 0x04;
	frame.data8[7] = hcuEngineCmdCrc(frame.data8, 7);
	receive(frame);
	lastCommand(command);
	EXPECT_TRUE(command.feedForwardHeld);
	EXPECT_NEAR(47, command.feedForward, EPS4D);
	EXPECT_TRUE(command.governorOn);
}

// Once the engine has reached the engage window a lost command is held, as in flight - also after
// the engine has dropped back below the window
TEST_F(ServoThrottleCan, lostCommandAfterRunUpHolds) {
	engineConfiguration->servoThrottleLostRequestIdle = 12;
	Sensor::setMockValue(SensorType::Rpm, 5800);
	send(runCmd(5000, 6000, true));
	servo().onFastCallback();
	ASSERT_TRUE(servo().isRunUpDone());

	Sensor::setMockValue(SensorType::Rpm, 5000);
	eth.moveTimeForwardMs(PWM_INPUT_TPS_TIMEOUT_MS + 50);
	servo().onFastCallback();
	EXPECT_FALSE(servo().isRequestValid());
	EXPECT_TRUE(servo().isRunUpDone());
	EXPECT_NEAR(50, engine->outputChannels.servoThrottleRequest, EPS4D) << "feed-forward held";
}

// ---- REJOIN: the engine's return without the controller (clearwater HZ-92) ----

// The hybrid controller flies on the electric motor alone and keeps the engine idling: a 12 % held
// feed-forward, with REJOIN (byte 0 bit 3) and the autopilot's own feed-forward in byte 6. When the
// command is lost the motor has lost its own as well.
class ServoThrottleRejoin : public ServoThrottleCan {
protected:
	void SetUp() override {
		ServoThrottleCan::SetUp();
		engineConfiguration->servoGovernorMinRequest = 20;
		engineConfiguration->servoThrottleLostRequestIdle = 12;
	}

	void sendElectric(uint8_t rejoinFeedForward, uint16_t targetRpm = 6000, bool governorOn = true) {
		auto frame = makeFrame(runCmd(1200, targetRpm, governorOn), counter++);
		frame.data8[0] |= 0x04 | 0x08;
		frame.data8[6] = rejoinFeedForward;
		frame.data8[7] = hcuEngineCmdCrc(frame.data8, 7);
		receive(frame);
	}

	void step(float rpm) {
		Sensor::setMockValue(SensorType::Rpm, rpm);
		servo().onFastCallback();
	}

	// Governed flight, then electric flight at 1800 rpm
	void flyElectric(uint8_t rejoinFeedForward) {
		send(runCmd(5000, 6000, true));
		step(6000);
		ASSERT_TRUE(servo().isRunUpDone());
		sendElectric(rejoinFeedForward);
		step(1800);
		ASSERT_EQ(ServoGovernorState::Following, servo().getState());
		ASSERT_NEAR(12, servo().getCommandPercent(), EPS4D);
	}

	void loseCommand() {
		eth.moveTimeForwardMs(PWM_INPUT_TPS_TIMEOUT_MS + 1);
	}
};

TEST_F(ServoThrottleRejoin, bitAndFeedForwardAreDecoded) {
	send(runCmd(4700, 6000, true));
	HcuEngineCommand command;
	lastCommand(command);
	EXPECT_FALSE(command.rejoin);
	EXPECT_NEAR(0, command.rejoinFeedForward, EPS4D);

	sendElectric(111);
	lastCommand(command);
	EXPECT_TRUE(command.rejoin);
	EXPECT_NEAR(55.5, command.rejoinFeedForward, EPS4D);
	EXPECT_NEAR(12, command.feedForward, EPS4D);

	sendElectric(255);
	lastCommand(command);
	EXPECT_NEAR(100, command.rejoinFeedForward, EPS4D);
}

// Holding the idle left the engine under servoGovernorMinRequest, idling to the ground
TEST_F(ServoThrottleRejoin, lostCommandInElectricFlight) {
	flyElectric(100);

	// Fresh to the timeout: idling
	eth.moveTimeForwardMs(PWM_INPUT_TPS_TIMEOUT_MS - 1);
	step(1800);
	EXPECT_NEAR(12, servo().getCommandPercent(), EPS4D);
	EXPECT_FALSE(servo().isRejoining());

	// Lost: full throttle up to the engage window (300 rpm)
	eth.moveTimeForwardMs(2);
	step(1800);
	EXPECT_EQ((uint8_t)HcuCommandState::Held, engine->outputChannels.servoThrottleCanCommand);
	EXPECT_TRUE(servo().isRejoining());
	EXPECT_EQ(ServoGovernorState::Following, servo().getState());
	EXPECT_NEAR(100, servo().getCommandPercent(), EPS4D);
	step(5699);
	EXPECT_NEAR(100, servo().getCommandPercent(), EPS4D);

	// In the window the governor engages on the autopilot's feed-forward: P = 0.01 * 300 = 3 %,
	// I = 0.02 * 0.005 * 300 = 0.03 %
	step(5700);
	EXPECT_EQ(ServoGovernorState::Governing, servo().getState());
	EXPECT_NEAR(50, engine->outputChannels.servoThrottleRequest, EPS4D);
	EXPECT_NEAR(53.03, servo().getCommandPercent(), 1e-3);

	// It holds the target alone, with the whole throttle range, also far under the window again
	for (int i = 0; i < 2000; i++) {
		step(4000);
	}
	EXPECT_EQ(ServoGovernorState::Governing, servo().getState());
	EXPECT_NEAR(50, engine->outputChannels.servoThrottleRequest, EPS4D);
	EXPECT_NEAR(100, servo().getCommandPercent(), EPS4D);
	EXPECT_TRUE(servo().isRejoining());
	EXPECT_FALSE(isEngineStopRequested());
}

// The controller back (a restart, or the bus): its command, whatever it is
TEST_F(ServoThrottleRejoin, freshCommandEndsIt) {
	flyElectric(100);
	loseCommand();
	step(3000);
	ASSERT_NEAR(100, servo().getCommandPercent(), EPS4D);

	sendElectric(100);
	step(3000);
	EXPECT_FALSE(servo().isRejoining());
	EXPECT_NEAR(12, servo().getCommandPercent(), EPS4D) << "idle again";

	loseCommand();
	step(5800);
	ASSERT_TRUE(servo().isRejoining());
	ASSERT_EQ(ServoGovernorState::Governing, servo().getState());
	send(runCmd(4000, 6000, true));
	step(6000);
	EXPECT_FALSE(servo().isRejoining());
	EXPECT_TRUE(servo().isFeedForwardLive());
	EXPECT_NEAR(40, servo().getCommandPercent(), EPS4D);

	// Lost again without REJOIN: held as ever
	loseCommand();
	step(3000);
	EXPECT_FALSE(servo().isRejoining());
	EXPECT_NEAR(40, engine->outputChannels.servoThrottleRequest, EPS4D);
}

// After a restart in flight the run-up is not done, and a lost command drops to the idle
// (lostCommandInRunUpDropsToIdle): not with REJOIN
TEST_F(ServoThrottleRejoin, overridesTheRunUpsIdle) {
	step(0);
	sendElectric(100);
	step(1800);
	ASSERT_FALSE(servo().isRunUpDone());
	loseCommand();
	step(1800);
	EXPECT_NEAR(100, servo().getCommandPercent(), EPS4D);
}

// An engine that stops ends it until the next fresh command: a start by hand, or on the ground after
// the controller has died, must not meet an open throttle
TEST_F(ServoThrottleRejoin, stoppedEngineEndsIt) {
	for (int idle : { 12, 0 }) {
		engineConfiguration->servoThrottleLostRequestIdle = static_cast<uint8_t>(idle);
		flyElectric(100);
		loseCommand();
		step(1800);
		ASSERT_NEAR(100, servo().getCommandPercent(), EPS4D);
		step(0);
		EXPECT_FALSE(servo().isRejoining());
		EXPECT_NEAR(12, servo().getCommandPercent(), EPS4D) << "the last request, the idle";
		step(1200);
		EXPECT_FALSE(servo().isRejoining());
		EXPECT_NEAR(12, servo().getCommandPercent(), EPS4D);
	}

	// Lost with the engine already stopped
	sendElectric(100);
	step(0);
	loseCommand();
	step(0);
	EXPECT_NEAR(12, servo().getCommandPercent(), EPS4D);
	step(1200);
	EXPECT_NEAR(12, servo().getCommandPercent(), EPS4D);
}

// Never under servoGovernorMinRequest, where the governor would let go of the engine
TEST_F(ServoThrottleRejoin, feedForwardKeepsTheGovernorOn) {
	flyElectric(20);
	loseCommand();
	step(1800);
	EXPECT_NEAR(100, servo().getCommandPercent(), EPS4D);
	step(6000);
	EXPECT_EQ(ServoGovernorState::Governing, servo().getState());
	EXPECT_NEAR(20, engine->outputChannels.servoThrottleRequest, EPS4D) << "not REJOIN_FF's 10 %";
}

// Without a target there is no speed to stop at: no full throttle. Without the governor the
// feed-forward passes through once the engine is in the window.
TEST_F(ServoThrottleRejoin, withoutATargetOrTheGovernor) {
	engineConfiguration->servoGovernorTargetRpm = 0;
	step(1800);
	sendElectric(100, /*targetRpm*/0);
	step(1800);
	loseCommand();
	step(1800);
	EXPECT_NEAR(50, servo().getCommandPercent(), EPS4D);

	sendElectric(100, 6000, /*governorOn*/false);
	step(1800);
	loseCommand();
	step(1800);
	EXPECT_NEAR(100, servo().getCommandPercent(), EPS4D);
	step(5700);
	EXPECT_EQ(ServoGovernorState::Passthrough, servo().getState());
	EXPECT_NEAR(50, servo().getCommandPercent(), EPS4D);
}

// The overspeed limit stays above it all
TEST_F(ServoThrottleRejoin, overspeedClosesTheThrottle) {
	engineConfiguration->servoThrottleOverspeedRpm = 7000;
	flyElectric(100);
	loseCommand();
	step(1800);
	step(7001);
	EXPECT_EQ(ServoGovernorState::Overspeed, servo().getState());
	EXPECT_NEAR(0, servo().getCommandPercent(), EPS4D);
	step(5900);
	EXPECT_EQ(ServoGovernorState::Governing, servo().getState());
	EXPECT_GT(servo().getCommandPercent(), 50);
}

// ---- RUN = 0: engine stop ----

TEST_F(ServoThrottleCan, stopAfterThreeConsecutiveRunZeroFrames) {
	const HcuCmd stop = stopCmd(1200);
	const HcuCmd run = runCmd(1200);

	send(stop);
	send(stop);
	EXPECT_FALSE(isEngineStopRequested());

	// RUN = 1 starts the count again
	send(run);
	send(stop);
	send(stop);
	EXPECT_FALSE(isEngineStopRequested());

	// Repeated counters do not count
	auto repeated = makeFrame(stop, counter - 1);
	receive(repeated);
	receive(repeated);
	EXPECT_FALSE(isEngineStopRequested());

	send(stop);
	EXPECT_TRUE(isEngineStopRequested());
	EXPECT_EQ((uint8_t)StopRequestedReason::CanCommand, engine->outputChannels.stopEngineCode);
}

TEST_F(ServoThrottleCan, stopHoldsWhileRunStaysZero) {
	const HcuCmd stop = stopCmd(1200);
	const HcuCmd run = runCmd(1200);

	send(stop);
	send(stop);
	send(stop);
	ASSERT_TRUE(isEngineStopRequested());

	// RUN stays 0 for 4 s, longer than engineShutDownPeriod: every frame renews the stop
	for (int i = 0; i < 400; i++) {
		eth.moveTimeForwardMs(10);
		send(stop);
		ASSERT_TRUE(isEngineStopRequested()) << "frame " << i;
	}

	// Commands lost while RUN = 0 (held): the window runs out engineShutDownPeriod later
	eth.moveTimeForwardMs(2900);
	EXPECT_TRUE(isEngineStopRequested());
	eth.moveTimeForwardMs(200);
	EXPECT_FALSE(isEngineStopRequested());
	engine->outputChannels.stopEngineCode = 0;

	// RUN = 1 re-arms: the next run of three RUN = 0 frames stops again
	send(run);
	send(stop);
	send(stop);
	EXPECT_EQ(0, engine->outputChannels.stopEngineCode);
	send(stop);
	EXPECT_EQ((uint8_t)StopRequestedReason::CanCommand, engine->outputChannels.stopEngineCode);
	EXPECT_TRUE(isEngineStopRequested());
}

// Counts the console lines that announce an engine stop (doScheduleStopEngine). count() drains the
// queued console lines the way the TS text-log request does (loggingSendOutputData, at most 16 lines
// a packet) and adds the stops among them. The queue holds 64 lines: drain before it fills.
class StopMessages : public TsChannelBase {
public:
	StopMessages() : TsChannelBase("stop messages") {
		resetLoggingForUnitTest();
	}

	void write(const uint8_t* buffer, size_t size, bool /*isEndOfPacket*/) override {
		m_packet.append(reinterpret_cast<const char*>(buffer), size);
	}

	size_t readTimeout(uint8_t* /*buffer*/, size_t /*size*/, int /*timeout*/) override {
		return 0;
	}

	int count() {
		while (true) {
			m_packet.clear();
			if (loggingSendOutputData(this) == 0) {
				break;
			}
			for (size_t at = m_packet.find(stopText); at != std::string::npos; at = m_packet.find(stopText, at + 1)) {
				m_count++;
			}
		}
		return m_count;
	}

private:
	static constexpr std::string_view stopText = "Let's stop this engine!";
	std::string m_packet;
	int m_count = 0;
};

// Every RUN = 0 frame after the stop renews its window (stopHoldsWhileRunStaysZero), but only the
// stop prints: at the command's 100 Hz a message per frame would fill the console
TEST_F(ServoThrottleCan, stopMessageWhileRunStaysZero) {
	StopMessages messages;
	const HcuCmd stop = stopCmd(1200);
	const HcuCmd run = runCmd(1200);

	send(stop);
	send(stop);
	EXPECT_EQ(0, messages.count());
	send(stop);
	EXPECT_EQ(1, messages.count());

	// RUN stays 0 for 1 s
	for (int i = 0; i < 100; i++) {
		eth.moveTimeForwardMs(10);
		send(stop);
	}
	EXPECT_TRUE(isEngineStopRequested());
	EXPECT_EQ(1, messages.count());
	EXPECT_EQ((uint8_t)StopRequestedReason::CanCommand, engine->outputChannels.stopEngineCode);

	// RUN = 1, then a new stop
	send(run);
	send(stop);
	send(stop);
	send(stop);
	EXPECT_EQ(2, messages.count());
}

// RUN = 1 after a CAN stop ends the stop window, so a new start is not fuel- and spark-cut for
// engineShutDownPeriod
TEST_F(ServoThrottleCan, runAfterStopEndsTheStopWindow) {
	const HcuCmd stop = stopCmd(1200);
	const HcuCmd run = runCmd(1200);

	send(stop);
	send(stop);
	send(stop);
	ASSERT_TRUE(isEngineStopRequested());

	eth.moveTimeForwardMs(10);
	send(run);
	EXPECT_FALSE(isEngineStopRequested());

	// A stop from another source is not cancelled by RUN frames that were already 1
	doScheduleStopEngine(StopRequestedReason::Lua);
	send(run);
	EXPECT_TRUE(isEngineStopRequested());
}

// ---- Config error ----

TEST_F(ServoThrottleCan, canSourceNeedsNoPwmInputPin) {
	resetConfigErrorStateForUnitTest();
	ASSERT_FALSE(isBrainPinValid(engineConfiguration->pwmInputTpsPin));

	engineConfiguration->canReadEnabled = true;
	EXPECT_FALSE(checkServoThrottleConfigError());

	engineConfiguration->canReadEnabled = false;
	EXPECT_TRUE(checkServoThrottleConfigError());
	EXPECT_TRUE(hasConfigError());

	resetConfigErrorStateForUnitTest();
}
