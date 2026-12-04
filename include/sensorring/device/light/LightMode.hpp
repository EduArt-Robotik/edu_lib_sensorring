// Copyright (c) 2026 EduArt Robotik GmbH

/**
 * @file   LightMode.hpp
 * @author EduArt Robotik GmbH
 * @brief  Light mode definition
 * @date   2025-11-20
 */

#pragma once

#include <cstdint>

namespace eduart {

namespace sensorring {

namespace device {

/**
 * @enum LightMode
 * @brief Light mode enumeration.
 */
enum class LightMode : std::uint8_t {
  Off,            ///< All LEDs off.
  Dimmed,         ///< Low-brightness white illumination.
  HighBeam,       ///< Full-brightness white illumination.
  FlashAll,       ///< All LEDs flash simultaneously.
  FlashLeft,      ///< Left-side LEDs flash (turn signal).
  FlashRight,     ///< Right-side LEDs flash (turn signal).
  Pulsation,      ///< Brightness pulses in and out.
  Rotation,       ///< Rotation effect per board.
  Running,        ///< Running-light animation.
  MapDistance,    ///< Color encodes proximity distance data.
  FixedColor,     ///< Solid user-defined RGB color.
  PulsationColor, ///< Pulsation with user-defined RGB color.
  IndividualColor ///< Per-LED individually addressable color.
};

} // namespace device

} // namespace sensorring

} // namespace eduart