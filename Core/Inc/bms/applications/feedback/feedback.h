/*!
 * \file feedback.h
 * \date 2026-11-10
 * \author Antonio Gelain [antonio.gelain2@gmail.com]
 * \author Alessandro Giustina [giustinalessandro@gmail.com]
 *
 * \brief Data types and structures for the feedback handling
 *
 * \details The indices below name the physical signals as they come out of
 *          the hardware, with their original polarity (e.g. AIRN_OPEN_MEC is
 *          high when the AIR- is open). The translation to the mainboard
 *          status conditions (e.g. AIRN_CLOSED) is done by the module checks
 */

#ifndef FEEDBACK_H
#define FEEDBACK_H

#include <stdbool.h>
#include <stddef.h>

#include "mainboard-conf.h"
#include "mainboard-def.h"
#include "watchdogs.h"

/*!
 * \brief Return code for the feedback module functions
 */
enum FeedbackReturnCode {
    FEEDBACK_RC_OK,            /*!< The function executed succesfully */
    FEEDBACK_RC_INVALID_INDEX, /*!< The given feedback index is out of range */
    FEEDBACK_RC_ERROR          /*!< An error occurred during the execution of the function */
};

/*!
 * \brief Indices of the digital feedback (read from GPIOs)
 */
enum FeedbackDigitalIndex {
    FEEDBACK_DIGITAL_INDEX_AIRN_CLOSE_COM,            /*!< Readback of the AIR- command line, high when commanded closed */
    FEEDBACK_DIGITAL_INDEX_PRECHARGE_CLOSE_COM,       /*!< Readback of the precharge relay command line, high when commanded closed */
    FEEDBACK_DIGITAL_INDEX_AIRP_CLOSE_COM,            /*!< Readback of the AIR+ command line, high when commanded closed */
    FEEDBACK_DIGITAL_INDEX_PRECHARGE_OPEN_MEC,        /*!< Mechanical status of the precharge relay */
    FEEDBACK_DIGITAL_INDEX_TS_LESS_THAN_60V,          /*!< Less than 60V on the Tractive System */
    FEEDBACK_DIGITAL_INDEX_PLAUSIBLE_STATE_PERSISTED, /*!< Plausible state persisted value (prefer this over the other two) */
    FEEDBACK_DIGITAL_INDEX_PLAUSIBLE_STATE,           /*!< Raw plausible state value */
    FEEDBACK_DIGITAL_INDEX_AMS_FAULT_COCKPIT_LED,     /*!< AMS cockpit LED status */
    FEEDBACK_DIGITAL_INDEX_IMD_FAULT_COCKPIT_LED,     /*!< IMD cockpit LED status */
    FEEDBACK_DIGITAL_INDEX_INDICATOR_CONNECTED,       /*!< Voltage indicator connected */
    FEEDBACK_DIGITAL_INDEX_LATCH_RESET,               /*!< All the latches are reset */
    FEEDBACK_DIGITAL_INDEX_PLAUSIBLE_STATE_LATCHED,   /*!< Plausible state latched */
    FEEDBACK_DIGITAL_INDEX_AMS_FAULT_LATCHED,         /*!< AMS fault latched */
    FEEDBACK_DIGITAL_INDEX_IMD_FAULT_LATCHED,         /*!< IMD fault latched */
    FEEDBACK_DIGITAL_INDEX_EXT_FAULT_LATCHED,         /*!< External fault latched */
    FEEDBACK_DIGITAL_INDEX_HANDCART_CONNECTED,        /*!< The mainboard is connected to the handcart */
    FEEDBACK_DIGITAL_INDEX_COUNT                      /*!< Total number of digital feedback */
};

/*!
 * \brief Indices of the analog feedback (read from the ADC)
 *
 * \details The values are the voltage of the measured line, already converted
 *          through the divider by the sensing (see sensing.h), not the voltage at the pin.
 *          The nominal levels in the comments are line voltages; the high levels
 *          were measured on the bench with the FSM in IDLE, a low level is ~0 V
 *          unless stated otherwise. The thresholds are in mainboard-conf.h
 */
enum FeedbackAnalogIndex {
    FEEDBACK_ANALOG_INDEX_AIRN_OPEN_MEC,      /*!< Mechanical status of the AIR-: ~5.0 V open, 0-2.5 V closed (rises with the TS on) */
    FEEDBACK_ANALOG_INDEX_AIRP_OPEN_MEC,      /*!< Mechanical status of the AIR+: ~5.0 V open, 0-2.5 V closed (rises with the TS on) */
    FEEDBACK_ANALOG_INDEX_IMD_OK,             /*!< Status of the IMD: ~5.2 V ok */
    FEEDBACK_ANALOG_INDEX_PLAUSIBLE_STATE_RC, /*!< Plausible state after the RC circuit: ~4.1 V plausible */
    FEEDBACK_ANALOG_INDEX_TSAL_GREEN,         /*!< Status of the TSAL: ~4.7 V green */
    FEEDBACK_ANALOG_INDEX_PROBING_3V3,        /*!< Feedback on the 3V3 line: ~3.3 V nominal, valid between 1.4 V and 3.8 V */
    FEEDBACK_ANALOG_INDEX_SD_IMD_FB,          /*!< Shutdown IMD node feedback: ~4.2 V closed */
    FEEDBACK_ANALOG_INDEX_SD_AMS_FB,          /*!< Shutdown AMS node feedback: ~18 V closed (follows the SD supply) */
    FEEDBACK_ANALOG_INDEX_SD_OUT,             /*!< Shutdown out: ~18 V closed (follows the SD supply) */
    FEEDBACK_ANALOG_INDEX_SD_IN,              /*!< Shutdown in: ~18 V closed (follows the SD supply) */
    FEEDBACK_ANALOG_INDEX_SD_END,             /*!< Shutdown end, before the AIRs: ~18 V closed (follows the SD supply) */
    FEEDBACK_ANALOG_INDEX_V5_MCU,             /*!< Feedback on the 5V line: ~5.0 V nominal (reads lower with the handcart) */
    FEEDBACK_ANALOG_INDEX_COUNT               /*!< Total number of analog feedback */
};

/*!
 * \brief Logical status of an analog feedback, obtained from its filtered voltage
 */
enum FeedbackAnalogStatus {
    FEEDBACK_ANALOG_STATUS_LOW,   /*!< The value is logically low */
    FEEDBACK_ANALOG_STATUS_ERROR, /*!< The value is between the thresholds, so it is implausible */
    FEEDBACK_ANALOG_STATUS_HIGH,  /*!< The value is logically high */
    FEEDBACK_ANALOG_STATUS_COUNT
};

/*!
 * \brief Pipeline of a single digital feedback
 */
struct FeedbackDigitalValue {
    volatile bool buffer[FEEDBACK_BUFFER_SIZE]; /*!< Circular buffer of the raw samples */
    volatile size_t head;                       /*!< Index where the next sample is written */
    volatile bool ready;                        /*!< True once the buffer is full, false otherwise */

    volatile bool filtered; /*!< Filtered value (majority of the samples) */
};

/*!
 * \brief Pipeline of a single analog feedback
 */
struct FeedbackAnalogValue {
    volatile volt buffer[FEEDBACK_BUFFER_SIZE]; /*!< Circular buffer of the raw samples */
    volatile size_t head;                       /*!< Index where the next sample is written */
    volatile bool ready;                        /*!< True once the buffer is full, false otherwise */

    volatile volt filtered;                    /*!< Filtered value */
    volatile enum FeedbackAnalogStatus status; /*!< Logical status of the filtered value */
};

/*!
 * \brief How the thresholds of an analog feedback are interpreted
 */
enum FeedbackAnalogThresholdMode {
    FEEDBACK_ANALOG_THRESHOLD_MODE_STEP,  /*!< value <= low is LOW, value >= high is HIGH, in between is ERROR */
    FEEDBACK_ANALOG_THRESHOLD_MODE_WINDOW /*!< low <= value <= high is HIGH, outside is LOW */
};

/*!
 * \brief Threshold profile of an analog feedback
 *
 * \details The limits always satisfy low < high, the mode defines their meaning
 */
struct FeedbackAnalogThreshold {
    volt low;                              /*!< Low threshold in V */
    volt high;                             /*!< High threshold in V */
    enum FeedbackAnalogThresholdMode mode; /*!< Interpretation of the limits */
};

/*!
 * \brief Internal handler of the feedback module
 *
 * \warning This structure should never be used outside of this module
 */
struct FeedbackHandler {
    struct FeedbackDigitalValue digital[FEEDBACK_DIGITAL_INDEX_COUNT]; /*!< The digital feedback */
    struct FeedbackAnalogValue analog[FEEDBACK_ANALOG_INDEX_COUNT];    /*!< The analog feedback */

    struct Watchdog error_watchdogs[FEEDBACK_ANALOG_INDEX_COUNT]; /*!< One per analog feedback, running while it is in error */

    bool is_ready;    /*!< True once every feedback buffer is full, the filtered values are meaningful only then */
    bool initialized; /*!< True once the watchdogs are initialized */
};

#endif // FEEDBACK_H
