/**
 * @file servo_throttle.h
 *
 * Throttle driven by an RC-style servo (1-2 ms pulse) on servoThrottlePin.
 *
 * The throttle request (servoThrottleRequestSource) arrives either
 * - as a servo pulse on pwmInputTpsPin, e.g. the throttle-curve channel of an autopilot (collective
 *   feed-forward plus idle / motor interlock / autorotation states), or
 * - as the hybrid controller's HCU_ENGINE_CMD CAN frame (servo_throttle_can.h), which also carries
 *   the governor target and on/off and a run/stop request. With it the governor target is the
 *   frame's TARGET_RPM (servoGovernorTargetRpm when that is 0) and the governor runs only while
 *   both servoGovernorEnabled and the frame's GOV_ON are set.
 * rusEFI turns the request into the servo command. The throttle has no position sensor, so TPS1
 * reports the command - or, with servoThrottleFullTravelMs set, a model of the servo position that
 * follows the command at the servo's speed (so acceleration enrichment sees the real throttle motion).
 *
 * Request handling: if the request is lost (no pulses, an implausible pulse, or no fresh CAN
 * command) the last request is held - for CAN with its governor target and on/off; before the first
 * valid request the throttle is commanded closed. Exception, the run-up: until RPM has first reached
 * the governor engage window (target minus servoGovernorEngageWindow) since the engine started, a lost
 * request drops to servoThrottleLostRequestIdle (when set, and never above the last request), so a
 * lost link does not hold the engine - and a rotor behind its clutch - at a part throttle. A stopped
 * engine (RPM 0) starts a new run-up.
 *
 * Engine return (CAN, the frame's REJOIN): the command is lost while the engine idles and the sender
 * carries the load on another drive, which is lost with it. The throttle then opens fully until RPM
 * reaches the governor engage window and the governor takes over on the frame's REJOIN_FF, with the
 * whole throttle range as for any lost request (full throttle held on would carry the engine
 * through the target). It overrides both the held request and servoThrottleLostRequestIdle. Only for
 * an engine that turns: RPM 0 ends it until the next fresh command, so an engine that has died or
 * landed is not cranked into an open throttle. Without a target there is no full throttle.
 *
 * Modes:
 * - passthrough (governor disabled): command = request.
 * - governor: the request is feed-forward and a PID trim holds servoGovernorTargetRpm. The
 *   governor engages once RPM comes within servoGovernorEngageWindow of the target - with
 *   servoGovernorEngageRampRpmPerS its reference then starts at the engine RPM and rises at that rate
 *   to the target, never below the engine RPM, so the trim does not start saturated by the engagement
 *   error and carry the engine through the target - and is off
 *   (command follows the request) while the request is below servoGovernorMinRequest - that is how
 *   idle, motor interlock off and autorotation reach the throttle. A lost request keeps the
 *   governor holding speed on the last feed-forward. While the feed-forward is not live - the
 *   request lost, or the CAN frame's FF_HELD set - it can lag the load by any amount, so the
 *   trim may use the whole throttle range instead of servoGovernorPid min/max and the governor
 *   alone holds the target; once the feed-forward is live again the trim restarts from zero.
 * Overspeed (servoThrottleOverspeedRpm, both modes): the throttle is closed until RPM falls back.
 *
 * The output is started once at boot (hardware PWM timer channels are never released), so a pin
 * or frame-rate change needs a power cycle. Pulse-width calibration and governor settings apply live.
 */

#pragma once

#include "engine_module.h"
#include "rusefi_types.h"
#include "efi_pid.h"

enum class ServoGovernorState : uint8_t {
	// Governor disabled in the configuration: command = request
	Passthrough = 0,
	// Governor enabled but not governing (spool-up, low request, no RPM): command = request
	Following = 1,
	// Command = request + PID trim
	Governing = 2,
	// Above the overspeed limit: throttle closed
	Overspeed = 3,
};

class ServoThrottle : public EngineModule {
public:
	void onFastCallback() override;

	// One control step: request (may be invalid), engine RPM (may be invalid), time step. Governor
	// target and enable from the configuration.
	void update(SensorResult request, SensorResult rpm, float dtSeconds);
	// Same with the effective governor target and enable (CAN request source), whether the sender
	// holds the feed-forward (FF_HELD), and the feed-forward for the engine return, invalid when the
	// last command did not ask for one (REJOIN, REJOIN_FF)
	void update(SensorResult request, SensorResult rpm, float dtSeconds, float governorTargetRpm, bool governorEnabled,
		bool feedForwardHeld = false, SensorResult rejoinFeedForward = UnexpectedCode::Unknown);

	// Output pulse width for a throttle position: closedUs at 0%, openUs at 100%
	static float positionToPulseUs(percent_t position, float closedUs, float openUs);

	percent_t getCommandPercent() const {
		return m_commandPercent;
	}

	// Modelled servo position, reported as TPS1
	percent_t getPositionPercent() const {
		return m_positionPercent;
	}

	float getCommandPulseUs() const {
		return m_commandPulseUs;
	}

	bool isRequestValid() const {
		return m_requestValid;
	}

	ServoGovernorState getState() const {
		return m_state;
	}

	percent_t getTrim() const {
		return m_trim;
	}

	// The request is valid and not held by its sender
	bool isFeedForwardLive() const {
		return m_feedForwardLive;
	}

	// RPM has reached the governor engage window since the engine started
	bool isRunUpDone() const {
		return m_runUpDone;
	}

	// The request is lost and the engine is being brought back, or has been, without it (REJOIN)
	bool isRejoining() const {
		return m_rejoinState == RejoinState::Accelerating || m_rejoinState == RejoinState::Governing;
	}

	// The governor's reference: the engagement ramp while it runs, else the target (last step)
	float getReference() const {
		return m_reference;
	}

	// Overspeed entries since boot, wrapping. reset() keeps it, so a reader counts by difference.
	uint8_t getOverspeedEntries() const {
		return m_overspeedEntries;
	}

	// Back to "closed, no request seen yet"
	void reset();

private:
	enum class RejoinState : uint8_t {
		// Not asked for by the last fresh request, or ended by RPM 0
		Off,
		// The request is fresh and asks for it
		Armed,
		// Request lost: full throttle up to the governor engage window
		Accelerating,
		// The engine has reached the window: REJOIN_FF
		Governing,
	};

	void updateRejoin(bool requestValid, bool isSpinning, bool isInEngageWindow, bool isRequested);

	ServoGovernorState governorStep(percent_t feedForward, SensorResult rpm, float dtSeconds, float target,
		bool feedForwardLive);

	Pid m_pid;
	// The last request, or the idle a request lost in the run-up drops to
	percent_t m_heldRequest = 0;
	// What the governor works from: that, or the engine return's own
	percent_t m_feedForward = 0;
	percent_t m_commandPercent = 0;
	percent_t m_positionPercent = 0;
	percent_t m_trim = 0;
	float m_commandPulseUs = 0;
	bool m_requestValid = false;
	bool m_runUpDone = false;
	bool m_feedForwardLive = false;
	// Engagement ramp (servoGovernorEngageRampRpmPerS) still below the target
	bool m_ramping = false;
	float m_reference = 0;
	uint8_t m_overspeedEntries = 0;
	RejoinState m_rejoinState = RejoinState::Off;
	ServoGovernorState m_state = ServoGovernorState::Passthrough;
};

bool isServoThrottleEnabled();

// TPS1 as the servo command; called from initTps()/deinitTps()
void initServoThrottleTps();
void deinitServoThrottleTps();

// Starts the servo output; called once at boot
void initServoThrottleOutput();

// refreshConfigErrorState() producer: raises a config error and returns true while the servo
// output is configured without a request input (no PWM input pin, or CAN source with CAN read off)
bool checkServoThrottleConfigError();
