// Copyright (c) 2026 EduArt Robotik GmbH
/**
 * @file   SensorBoardType.hpp
 * @author EduArt Robotik GmbH
 * @brief  Board type enum for sensor board hardware variants (matches firmware).
 * @date   2026-02-17
 */

#pragma once

#include <ostream>
#include <string>

#include "sensorring/platform/SensorringBaseExport.hpp"

namespace eduart {

namespace sensorring {

namespace board {

/**
 * @enum SensorBoardType
 * @brief Hardware variant of a sensor board.
 */
enum class SensorBoardType {
  Sidepanel, ///< Sidepanel board.
  Headlight, ///< Headlight board.
  Taillight, ///< Taillight board.
  Minipanel, ///< Minipanel board.
  Undefined  ///< Board type could not be determined.
};

/**
 * @brief Format sensor board type as string.
 * @return Sensor board type string.
 */
SENSORRING_BASE_EXPORT std::string toString(SensorBoardType type) noexcept;

/**
 * @brief Stream sensor board type as string.
 * @param[in] os Output stream.
 * @param[in] type Sensor board type to print.
 * @return Reference to os.
 */
SENSORRING_BASE_EXPORT std::ostream& operator<<(std::ostream& os, const SensorBoardType type) noexcept;

} // namespace board

} // namespace sensorring

} // namespace eduart
