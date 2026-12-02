/*!
 * \file serializer-api.c
 * \date 2026-11-10
 * \author Alessandro Giustina [giustinalessandro@gmail.com]
 *
 * \brief CAN serializer: gets the updated values and builds the packets to send
 *
 * \details Every function fills a SerializerMessage with the frame ID and the signals of one
 * primary network message; the caller turns it into bytes with can_primary_api_serialize_from_id.
 * The only BMS network message, the balancing set, fills a SerializerBmsMessage instead, to be
 * serialized with can_bms_api_serialize_from_id.
 *
 * Primary network messages:
 * - TSAC status (1 message, mainboard and cellboards FSM state)
 * - Balancing (1 for each cellboard)
 * - Balancing temperatures (1 for each cellboard, discharge resistor temperatures)
 * - Cooling temperatures (2 messages)
 * - Current (1 message)
 * - Errors (1 for the mainboard, 3 for the cellboards, 2 cellboards each)
 * - Feedback (1 message)
 * - IMD (1 message)
 * - Internal voltages (1 message)
 * - Shutdown (2 messages, shutdown nodes and shutdown feedback)
 * - Temperatures (1 for each cellboard, 1 for general info)
 * - Version (4 messages, firmware and libcan version and version info)
 * - Cellboard versions (4 for each cellboard, relayed from the BMS network)
 * - Voltages (1 for each cellboard)
 *
 * BMS network messages:
 * - Balancing set (1 message, balancing start, target and threshold for the cellboards)
 *
 * libcan generates a distinct struct for each cellboard (TsacCellboard1Voltage, TsacCellboard2Voltage, ...)
 * but all of them share the same layout and live at offset 0 of the same messages union, so every
 * per-cellboard message is written through the cellboard 1 member of the union and a table gives
 * the frame ID of each cellboard. The static assertions below break the build if a libcan update
 * makes the layouts diverge. The cellboard errors messages are the exception: each one names its
 * fields after the two cellboards it carries, so they are filled field by field.
 */

#include "serializer-api.h"

#include <stddef.h>
#include <string.h>
#include <time.h>

#include "eagletrt-api.h"
#include "can-bms.h"
#include "can-primary.h"
#include "can-version.h"
#include "mainboard-conf.h"
#include "mainboard-def.h"
#include "bal-control-api.h"
#include "cellboards-monitor-api.h"
#include "feedback-api.h"
#include "internal-temperatures-api.h"
#include "internal-voltages-api.h"
#include "mainboard-fsm-api.h"
#include "mainboard-fsm.h"
#include "mainboard-status-api.h"
#include "sensing-api.h"
#include "temperatures-api.h"
#include "voltages-api.h"

// Every cellboard message must have the same layout as the cellboard 1 one
static_assert(sizeof(struct CanPrimaryTsaccellboard2balancing) == sizeof(struct CanPrimaryTsaccellboard1balancing), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard3balancing) == sizeof(struct CanPrimaryTsaccellboard1balancing), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard4balancing) == sizeof(struct CanPrimaryTsaccellboard1balancing), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard5balancing) == sizeof(struct CanPrimaryTsaccellboard1balancing), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard6balancing) == sizeof(struct CanPrimaryTsaccellboard1balancing), "Layout mismatch");

static_assert(sizeof(struct CanPrimaryTsaccellboard2voltage) == sizeof(struct CanPrimaryTsaccellboard1voltage), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard3voltage) == sizeof(struct CanPrimaryTsaccellboard1voltage), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard4voltage) == sizeof(struct CanPrimaryTsaccellboard1voltage), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard5voltage) == sizeof(struct CanPrimaryTsaccellboard1voltage), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard6voltage) == sizeof(struct CanPrimaryTsaccellboard1voltage), "Layout mismatch");

static_assert(sizeof(struct CanPrimaryTsaccellboard2temperature) == sizeof(struct CanPrimaryTsaccellboard1temperature), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard3temperature) == sizeof(struct CanPrimaryTsaccellboard1temperature), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard4temperature) == sizeof(struct CanPrimaryTsaccellboard1temperature), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard5temperature) == sizeof(struct CanPrimaryTsaccellboard1temperature), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard6temperature) == sizeof(struct CanPrimaryTsaccellboard1temperature), "Layout mismatch");

static_assert(sizeof(struct CanPrimaryTsaccellboard2balancingtemperature) == sizeof(struct CanPrimaryTsaccellboard1balancingtemperature), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard3balancingtemperature) == sizeof(struct CanPrimaryTsaccellboard1balancingtemperature), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard4balancingtemperature) == sizeof(struct CanPrimaryTsaccellboard1balancingtemperature), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard5balancingtemperature) == sizeof(struct CanPrimaryTsaccellboard1balancingtemperature), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard6balancingtemperature) == sizeof(struct CanPrimaryTsaccellboard1balancingtemperature), "Layout mismatch");

static_assert(sizeof(struct CanPrimaryTsaccellboard2version) == sizeof(struct CanPrimaryTsaccellboard1version), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard3version) == sizeof(struct CanPrimaryTsaccellboard1version), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard4version) == sizeof(struct CanPrimaryTsaccellboard1version), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard5version) == sizeof(struct CanPrimaryTsaccellboard1version), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard6version) == sizeof(struct CanPrimaryTsaccellboard1version), "Layout mismatch");

static_assert(sizeof(struct CanPrimaryTsaccellboard2versioninfo) == sizeof(struct CanPrimaryTsaccellboard1versioninfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard3versioninfo) == sizeof(struct CanPrimaryTsaccellboard1versioninfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard4versioninfo) == sizeof(struct CanPrimaryTsaccellboard1versioninfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard5versioninfo) == sizeof(struct CanPrimaryTsaccellboard1versioninfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard6versioninfo) == sizeof(struct CanPrimaryTsaccellboard1versioninfo), "Layout mismatch");

static_assert(sizeof(struct CanPrimaryTsaccellboard2libcanversion) == sizeof(struct CanPrimaryTsaccellboard1libcanversion), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard3libcanversion) == sizeof(struct CanPrimaryTsaccellboard1libcanversion), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard4libcanversion) == sizeof(struct CanPrimaryTsaccellboard1libcanversion), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard5libcanversion) == sizeof(struct CanPrimaryTsaccellboard1libcanversion), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard6libcanversion) == sizeof(struct CanPrimaryTsaccellboard1libcanversion), "Layout mismatch");

static_assert(sizeof(struct CanPrimaryTsaccellboard2libcanversioninfo) == sizeof(struct CanPrimaryTsaccellboard1libcanversioninfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard3libcanversioninfo) == sizeof(struct CanPrimaryTsaccellboard1libcanversioninfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard4libcanversioninfo) == sizeof(struct CanPrimaryTsaccellboard1libcanversioninfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard5libcanversioninfo) == sizeof(struct CanPrimaryTsaccellboard1libcanversioninfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard6libcanversioninfo) == sizeof(struct CanPrimaryTsaccellboard1libcanversioninfo), "Layout mismatch");

// The discharge resistor temperatures are copied as a plain float array: the message must contain nothing but them
static_assert(sizeof(struct CanPrimaryTsaccellboard1balancingtemperature) == CELLBOARD_SEGMENT_DISCHARGE_TEMP_COUNT * sizeof(float), "Unexpected balancing temperature layout");

/*! \brief Number of bytes of the balancing status flag carried by the balancing message */
#define SERIALIZER_BALANCING_FLAG_SIZE ((CELLBOARD_SEGMENT_SERIES_COUNT + 7U) / 8U)

static_assert(SERIALIZER_BALANCING_FLAG_SIZE <= sizeof(uint32_t), "Too many cells for the balancing flag");
static_assert(sizeof(struct CanPrimaryTsaccellboard1balancing) == SERIALIZER_BALANCING_FLAG_SIZE, "Unexpected balancing layout");

// Every group carries the same number of floats, the last one can have unused slots
static_assert(sizeof(union CanPrimaryTsaccellboard1voltageGroupPayload) == SERIALIZER_VOLTAGES_PER_GROUP * sizeof(float), "Unexpected voltage group layout");
static_assert(sizeof(union CanPrimaryTsaccellboard1temperatureGroupPayload) == SERIALIZER_TEMPERATURES_PER_GROUP * sizeof(float), "Unexpected temperature group layout");

// The errors messages of all the cellboards are written through the cellboard 1 member
static_assert(sizeof(struct CanPrimaryTsaccellboard2error) == sizeof(struct CanPrimaryTsaccellboard1error), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard3error) == sizeof(struct CanPrimaryTsaccellboard1error), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard4error) == sizeof(struct CanPrimaryTsaccellboard1error), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard5error) == sizeof(struct CanPrimaryTsaccellboard1error), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard6error) == sizeof(struct CanPrimaryTsaccellboard1error), "Layout mismatch");

// The cellboard errors message carries 10 errors and 13 open wires
static_assert(CELLBOARDS_MONITOR_ERROR_COUNT == 10U, "The cellboard errors message carries 10 errors per cellboard");
static_assert(CELLBOARDS_MONITOR_OPEN_WIRE_COUNT == 13U, "The cellboard errors message carries 13 open wires per cellboard");

// The voltage and temperature info messages of all the cellboards are written through the cellboard 1 member
static_assert(sizeof(struct CanPrimaryTsaccellboard2voltageinfo) == sizeof(struct CanPrimaryTsaccellboard1voltageinfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard3voltageinfo) == sizeof(struct CanPrimaryTsaccellboard1voltageinfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard4voltageinfo) == sizeof(struct CanPrimaryTsaccellboard1voltageinfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard5voltageinfo) == sizeof(struct CanPrimaryTsaccellboard1voltageinfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard6voltageinfo) == sizeof(struct CanPrimaryTsaccellboard1voltageinfo), "Layout mismatch");

static_assert(sizeof(struct CanPrimaryTsaccellboard2temperatureinfo) == sizeof(struct CanPrimaryTsaccellboard1temperatureinfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard3temperatureinfo) == sizeof(struct CanPrimaryTsaccellboard1temperatureinfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard4temperatureinfo) == sizeof(struct CanPrimaryTsaccellboard1temperatureinfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard5temperatureinfo) == sizeof(struct CanPrimaryTsaccellboard1temperatureinfo), "Layout mismatch");
static_assert(sizeof(struct CanPrimaryTsaccellboard6temperatureinfo) == sizeof(struct CanPrimaryTsaccellboard1temperatureinfo), "Layout mismatch");

/*! \brief Frame ID of the balancing message of each cellboard */
EAGLETRT_STATIC const enum CanPrimaryMessageFrameId balancing_frame_ids[CELLBOARD_COUNT] = {
    [CELLBOARD_ID_0] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD1BALANCING,
    [CELLBOARD_ID_1] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD2BALANCING,
    [CELLBOARD_ID_2] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD3BALANCING,
    [CELLBOARD_ID_3] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD4BALANCING,
    [CELLBOARD_ID_4] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD5BALANCING,
    [CELLBOARD_ID_5] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD6BALANCING,
};

/*! \brief Frame ID of the discharge resistor temperatures message of each cellboard */
EAGLETRT_STATIC const enum CanPrimaryMessageFrameId balancing_temperatures_frame_ids[CELLBOARD_COUNT] = {
    [CELLBOARD_ID_0] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD1BALANCINGTEMPERATURE,
    [CELLBOARD_ID_1] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD2BALANCINGTEMPERATURE,
    [CELLBOARD_ID_2] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD3BALANCINGTEMPERATURE,
    [CELLBOARD_ID_3] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD4BALANCINGTEMPERATURE,
    [CELLBOARD_ID_4] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD5BALANCINGTEMPERATURE,
    [CELLBOARD_ID_5] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD6BALANCINGTEMPERATURE,
};

/*! \brief Frame ID of the cell voltages message of each cellboard */
EAGLETRT_STATIC const enum CanPrimaryMessageFrameId voltages_frame_ids[CELLBOARD_COUNT] = {
    [CELLBOARD_ID_0] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD1VOLTAGE,
    [CELLBOARD_ID_1] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD2VOLTAGE,
    [CELLBOARD_ID_2] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD3VOLTAGE,
    [CELLBOARD_ID_3] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD4VOLTAGE,
    [CELLBOARD_ID_4] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD5VOLTAGE,
    [CELLBOARD_ID_5] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD6VOLTAGE,
};

/*! \brief Frame ID of the cell temperatures message of each cellboard */
EAGLETRT_STATIC const enum CanPrimaryMessageFrameId temperatures_frame_ids[CELLBOARD_COUNT] = {
    [CELLBOARD_ID_0] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD1TEMPERATURE,
    [CELLBOARD_ID_1] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD2TEMPERATURE,
    [CELLBOARD_ID_2] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD3TEMPERATURE,
    [CELLBOARD_ID_3] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD4TEMPERATURE,
    [CELLBOARD_ID_4] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD5TEMPERATURE,
    [CELLBOARD_ID_5] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD6TEMPERATURE,
};

/*! \brief Frame ID of the firmware version number message of each cellboard */
EAGLETRT_STATIC const enum CanPrimaryMessageFrameId cellboard_version_frame_ids[CELLBOARD_COUNT] = {
    [CELLBOARD_ID_0] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD1VERSION,
    [CELLBOARD_ID_1] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD2VERSION,
    [CELLBOARD_ID_2] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD3VERSION,
    [CELLBOARD_ID_3] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD4VERSION,
    [CELLBOARD_ID_4] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD5VERSION,
    [CELLBOARD_ID_5] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD6VERSION,
};

/*! \brief Frame ID of the firmware version info message of each cellboard */
EAGLETRT_STATIC const enum CanPrimaryMessageFrameId cellboard_version_info_frame_ids[CELLBOARD_COUNT] = {
    [CELLBOARD_ID_0] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD1VERSIONINFO,
    [CELLBOARD_ID_1] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD2VERSIONINFO,
    [CELLBOARD_ID_2] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD3VERSIONINFO,
    [CELLBOARD_ID_3] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD4VERSIONINFO,
    [CELLBOARD_ID_4] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD5VERSIONINFO,
    [CELLBOARD_ID_5] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD6VERSIONINFO,
};

/*! \brief Frame ID of the libcan version number message of each cellboard */
EAGLETRT_STATIC const enum CanPrimaryMessageFrameId cellboard_libcan_version_frame_ids[CELLBOARD_COUNT] = {
    [CELLBOARD_ID_0] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD1LIBCANVERSION,
    [CELLBOARD_ID_1] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD2LIBCANVERSION,
    [CELLBOARD_ID_2] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD3LIBCANVERSION,
    [CELLBOARD_ID_3] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD4LIBCANVERSION,
    [CELLBOARD_ID_4] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD5LIBCANVERSION,
    [CELLBOARD_ID_5] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD6LIBCANVERSION,
};

/*! \brief Frame ID of the libcan version info message of each cellboard */
EAGLETRT_STATIC const enum CanPrimaryMessageFrameId cellboard_libcan_version_info_frame_ids[CELLBOARD_COUNT] = {
    [CELLBOARD_ID_0] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD1LIBCANVERSIONINFO,
    [CELLBOARD_ID_1] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD2LIBCANVERSIONINFO,
    [CELLBOARD_ID_2] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD3LIBCANVERSIONINFO,
    [CELLBOARD_ID_3] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD4LIBCANVERSIONINFO,
    [CELLBOARD_ID_4] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD5LIBCANVERSIONINFO,
    [CELLBOARD_ID_5] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD6LIBCANVERSIONINFO,
};

/*! \brief Frame ID of the errors message of each cellboard */
EAGLETRT_STATIC const enum CanPrimaryMessageFrameId cellboard_errors_frame_ids[CELLBOARD_COUNT] = {
    [CELLBOARD_ID_0] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD1ERROR,
    [CELLBOARD_ID_1] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD2ERROR,
    [CELLBOARD_ID_2] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD3ERROR,
    [CELLBOARD_ID_3] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD4ERROR,
    [CELLBOARD_ID_4] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD5ERROR,
    [CELLBOARD_ID_5] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD6ERROR,
};

/*! \brief Frame ID of the voltage info message of each cellboard */
EAGLETRT_STATIC const enum CanPrimaryMessageFrameId cellboard_voltage_info_frame_ids[CELLBOARD_COUNT] = {
    [CELLBOARD_ID_0] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD1VOLTAGEINFO,
    [CELLBOARD_ID_1] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD2VOLTAGEINFO,
    [CELLBOARD_ID_2] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD3VOLTAGEINFO,
    [CELLBOARD_ID_3] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD4VOLTAGEINFO,
    [CELLBOARD_ID_4] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD5VOLTAGEINFO,
    [CELLBOARD_ID_5] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD6VOLTAGEINFO,
};

/*! \brief Frame ID of the temperature info message of each cellboard */
EAGLETRT_STATIC const enum CanPrimaryMessageFrameId cellboard_temperature_info_frame_ids[CELLBOARD_COUNT] = {
    [CELLBOARD_ID_0] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD1TEMPERATUREINFO,
    [CELLBOARD_ID_1] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD2TEMPERATUREINFO,
    [CELLBOARD_ID_2] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD3TEMPERATUREINFO,
    [CELLBOARD_ID_3] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD4TEMPERATUREINFO,
    [CELLBOARD_ID_4] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD5TEMPERATUREINFO,
    [CELLBOARD_ID_5] = CAN_PRIMARY_MESSAGE_FRAME_ID_TSACCELLBOARD6TEMPERATUREINFO,
};

/*!
 * \brief The global serializer handler
 */
EAGLETRT_STATIC struct SerializerHandler serializer_handler;

/*!
 * \brief Set the frame ID of a message and clear its signals
 *
 * \param[out] message The message to reset
 * \param[in] frame_id The frame ID of the message
 */
EAGLETRT_STATIC void prv_reset_message(struct SerializerMessage *message, enum CanPrimaryMessageFrameId frame_id) {
    memset(message, 0, sizeof(*message));
    message->id = frame_id;
}

/*!
 * \brief Convert the IMD status to its CAN signal value
 *
 * \param[in] status The IMD status
 *
 * \return The CAN signal value, CAN_PRIMARY_TSAC_MAINBOARD_IMD_STATUS_INVALID if the status is unknown
 */
EAGLETRT_STATIC enum CanPrimaryTsacMainboardImdStatus prv_imd_status_to_can(enum Ir1553204Status status) {
    switch (status) {
        case IR1553204_STATUS_SHORT_CIRCUIT:
            return CAN_PRIMARY_TSAC_MAINBOARD_IMD_STATUS_SHORT_CIRCUIT;
        case IR1553204_STATUS_NORMAL:
            return CAN_PRIMARY_TSAC_MAINBOARD_IMD_STATUS_NORMAL;
        case IR1553204_STATUS_UNDER_VOLTAGE:
            return CAN_PRIMARY_TSAC_MAINBOARD_IMD_STATUS_UNDERVOLTAGE;
        case IR1553204_STATUS_START_MEASURE:
            return CAN_PRIMARY_TSAC_MAINBOARD_IMD_STATUS_START_MEASURE;
        case IR1553204_STATUS_DEVICE_ERROR:
            return CAN_PRIMARY_TSAC_MAINBOARD_IMD_STATUS_DEVICE_ERROR;
        case IR1553204_STATUS_EARTH_FAULT:
            return CAN_PRIMARY_TSAC_MAINBOARD_IMD_STATUS_EARTH_FAULT;
        default:
            return CAN_PRIMARY_TSAC_MAINBOARD_IMD_STATUS_INVALID;
    }
}

/*!
 * \brief Convert the state of the mainboard FSM to its CAN signal value
 *
 * \details WAIT_OK and DISCHARGE_TS have no CAN value and are sent as IDLE, as the
 *          old FSM did: it waited for the ECU and opened the relays in IDLE
 *
 * \param[in] state The mainboard FSM state
 *
 * \return The CAN signal value, CAN_PRIMARY_TSAC_MAINBOARD_STATUS_FATAL if the state is unknown
 */
EAGLETRT_STATIC enum CanPrimaryTsacMainboardStatus prv_mainboard_state_to_can(enum MainboardFsmStateID state) {
    //TODO: Change this with new canlib
    switch (state) {
        case MAINBOARD_FSM_STATE_INIT:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_INIT;
        case MAINBOARD_FSM_STATE_IDLE:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_IDLE;
        case MAINBOARD_FSM_STATE_WAIT_OK:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_WAIT_OK;
        case MAINBOARD_FSM_STATE_DISCHARGE_TS:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_DISCHARGE_TS;
        case MAINBOARD_FSM_STATE_AIRN_CHECK:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_AIRN_CHECK;
        case MAINBOARD_FSM_STATE_PRECHARGE_CHECK:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_PRECHARGE_CHECK;
        case MAINBOARD_FSM_STATE_AIRP_CHECK:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_AIRP_CHECK;
        case MAINBOARD_FSM_STATE_TS_ON:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_TS_ON;
        case MAINBOARD_FSM_STATE_BALANCING_READ:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_BALANCING_READ;
        case MAINBOARD_FSM_STATE_BALANCING_DISCHARGE:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_BALANCING_DISCHARGE;
        case MAINBOARD_FSM_STATE_FLASH:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_FLASH;
        case MAINBOARD_FSM_STATE_FATAL:
        default:
            return CAN_PRIMARY_TSAC_MAINBOARD_STATUS_FATAL;
    }
}

/*!
 * \brief Convert the state of a cellboard to its CAN signal value
 *
 * \details The six cellboard status enums of the TsacStatus message share the same values,
 * the cellboard 1 one is used for all of them
 *
 * \param[in] state The cellboard state
 *
 * \return The CAN signal value, CAN_PRIMARY_TSAC_CELLBOARD_STATUS_ERROR if the state is unknown
 */
EAGLETRT_STATIC enum CanPrimaryTsacCellboardStatus prv_cellboard_state_to_can(enum CellboardsMonitorState state) {
    switch (state) {
        case CELLBOARDS_MONITOR_STATE_INIT:
            return CAN_PRIMARY_TSAC_CELLBOARD_STATUS_INIT;
        case CELLBOARDS_MONITOR_STATE_IDLE:
            return CAN_PRIMARY_TSAC_CELLBOARD_STATUS_IDLE;
        case CELLBOARDS_MONITOR_STATE_ERROR:
            return CAN_PRIMARY_TSAC_CELLBOARD_STATUS_ERROR;
        case CELLBOARDS_MONITOR_STATE_FLASH:
            return CAN_PRIMARY_TSAC_CELLBOARD_STATUS_FLASH;
        case CELLBOARDS_MONITOR_STATE_DISCHARGE:
            return CAN_PRIMARY_TSAC_CELLBOARD_STATUS_DISCHARGE;
        case CELLBOARDS_MONITOR_STATE_COOLDOWN:
            return CAN_PRIMARY_TSAC_CELLBOARD_STATUS_COOLDOWN;
        default:
            return CAN_PRIMARY_TSAC_CELLBOARD_STATUS_ERROR;
    }
}

void serializer_api_init(void) {
    memset(&serializer_handler, 0, sizeof(serializer_handler));

    // __DATE__ and __TIME__ are in the local time of the build machine, mktime treats them as the local time of the target
    struct tm time = { 0 };
    if (strptime(MAINBOARD_BUILD_TIME_STR, "%b %d %Y %H:%M:%S", &time) != NULL) {
        const time_t build_time = mktime(&time);
        serializer_handler.build_time = (build_time < 0) ? 0U : (uint32_t)build_time;
    }
}

// STATUS

enum SerializerReturnCode serializer_api_get_status_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACSTATUS);

    struct CanPrimaryTsacstatus *payload = &message->payload.tsacstatus;
    payload->mainboard_status = prv_mainboard_state_to_can(mainboard_fsm_api_get_state());
    payload->cellboard1_status = prv_cellboard_state_to_can(cellboards_monitor_api_get_state(CELLBOARD_ID_0));
    payload->cellboard2_status = prv_cellboard_state_to_can(cellboards_monitor_api_get_state(CELLBOARD_ID_1));
    payload->cellboard3_status = prv_cellboard_state_to_can(cellboards_monitor_api_get_state(CELLBOARD_ID_2));
    payload->cellboard4_status = prv_cellboard_state_to_can(cellboards_monitor_api_get_state(CELLBOARD_ID_3));
    payload->cellboard5_status = prv_cellboard_state_to_can(cellboards_monitor_api_get_state(CELLBOARD_ID_4));
    payload->cellboard6_status = prv_cellboard_state_to_can(cellboards_monitor_api_get_state(CELLBOARD_ID_5));
    return SERIALIZER_RC_OK;
}

// BALANCING

enum SerializerReturnCode serializer_api_get_balancing_set_message(struct SerializerBmsMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    memset(message, 0, sizeof(*message));
    message->id = CAN_BMS_MESSAGE_FRAME_ID_TSACMAINBOARDBALANCINGSET;

    struct CanBmsTsacmainboardbalancingset *payload = &message->payload.tsacmainboardbalancingset;
    payload->start = bal_control_api_is_discharging() ? 1U : 0U;
    payload->target = bal_control_api_get_target_voltage();
    payload->threshold = bal_control_api_get_threshold();
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_balancing_message(enum CellboardId cellboard, struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }
    if (cellboard >= CELLBOARD_COUNT) {
        return SERIALIZER_RC_INVALID_CELLBOARD;
    }

    prv_reset_message(message, balancing_frame_ids[cellboard]);

    // The cell flags are packed 1-bit bitfields; on GCC little-endian targets cell1 is bit 0
    // of the first byte, which is already the layout of the balancing status flag
    const uint32_t cells = bal_control_api_get_balancing_status(cellboard);
    memcpy(&message->payload.tsaccellboard1balancing, &cells, SERIALIZER_BALANCING_FLAG_SIZE);
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_balancing_info_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDBALANCINGINFO);

    struct CanPrimaryTsacmainboardbalancinginfo *payload = &message->payload.tsacmainboardbalancinginfo;
    payload->active = bal_control_api_is_discharging();
    payload->target = bal_control_api_get_target_voltage();
    payload->threshold = bal_control_api_get_threshold();
    payload->pack_balanced = bal_control_api_is_pack_balanced();
    return SERIALIZER_RC_OK;
}

// COOLING TEMPERATURES

enum SerializerReturnCode serializer_api_get_cooling_temperatures_1_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDCOOLINGTEMPERATURE1);

    struct CanPrimaryTsacmainboardcoolingtemperature1 *payload = &message->payload.tsacmainboardcoolingtemperature1;
    payload->inlet = internal_temperatures_api_get_value(INTERNAL_TEMPERATURES_INDEX_COOLING_INLET);
    payload->outlet1 = internal_temperatures_api_get_value(INTERNAL_TEMPERATURES_INDEX_COOLING_OUTLET_1);
    payload->outlet2 = internal_temperatures_api_get_value(INTERNAL_TEMPERATURES_INDEX_COOLING_OUTLET_2);
    payload->outlet3 = internal_temperatures_api_get_value(INTERNAL_TEMPERATURES_INDEX_COOLING_OUTLET_3);
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_cooling_temperatures_2_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDCOOLINGTEMPERATURE2);

    struct CanPrimaryTsacmainboardcoolingtemperature2 *payload = &message->payload.tsacmainboardcoolingtemperature2;
    payload->outlet4 = internal_temperatures_api_get_value(INTERNAL_TEMPERATURES_INDEX_COOLING_OUTLET_4);
    payload->outlet5 = internal_temperatures_api_get_value(INTERNAL_TEMPERATURES_INDEX_COOLING_OUTLET_5);
    payload->outlet6 = internal_temperatures_api_get_value(INTERNAL_TEMPERATURES_INDEX_COOLING_OUTLET_6);
    return SERIALIZER_RC_OK;
}

// CURRENT

enum SerializerReturnCode serializer_api_get_current_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDCURRENTINFO);

    const struct InternalVoltagesInfo info = internal_voltages_api_get_info();
    struct CanPrimaryTsacmainboardcurrentinfo *payload = &message->payload.tsacmainboardcurrentinfo;
    payload->current = info.current;
    payload->power = info.power;
    return SERIALIZER_RC_OK;
}

// ERRORS

enum SerializerReturnCode serializer_api_get_status_flags_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDSTATUSFLAGS);

    struct CanPrimaryTsacmainboardstatusflags *payload = &message->payload.tsacmainboardstatusflags;

    // Faults
    payload->fault_post = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_POST_FAILED);
    payload->fault_cell_undervoltage = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_CELL_UNDER_VOLTAGE);
    payload->fault_cell_overvoltage = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_CELL_OVER_VOLTAGE);
    payload->fault_cell_undertemperature = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_CELL_UNDER_TEMPERATURE);
    payload->fault_cell_overtemperature = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_CELL_OVER_TEMPERATURE);
    payload->fault_discharge_resistor_undertemperature = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_DISCHARGE_UNDER_TEMPERATURE);
    payload->fault_discharge_resistor_overtemperature = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_DISCHARGE_OVER_TEMPERATURE);
    payload->fault_overcurrent = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_OVER_CURRENT);
    payload->fault_overpower = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_OVER_POWER);
    payload->fault_cooling_undertemperature = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_COOLING_UNDER_TEMPERATURE);
    payload->fault_cooling_overtemperature = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_COOLING_OVER_TEMPERATURE);
    payload->fault_cellboard = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_CELLBOARD_FAULT);
    payload->fault_feedback = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_FEEDBACK_ERROR);
    payload->fault_imd = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_IMD_FAULT);
    payload->fault_voltage_indicator_disconnected = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_VOLTAGE_INDICATOR_DISCONNECTED);
    payload->fault_phc = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_PHC_FAULT);
    payload->fault_watchdogs = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_WATCHDOGS);
    payload->fault_stale_cell_voltages = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_STALE_CELL_VOLTAGES);
    payload->fault_stale_cell_temperatures = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_STALE_CELL_TEMPERATURES);
    payload->fault_stale_cellboard_status = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_STALE_CELLBOARD_STATUS);
    payload->fault_stale_current = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_STALE_CURRENT);
    payload->fault_stale_adc = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_STALE_ADC);
    payload->fault_stale_external_adc = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_STALE_EXTERNAL_ADC);
    payload->fault_stale_imd = mainboard_status_api_is_fault_set(MAINBOARD_STATUS_FAULT_STALE_IMD);

    // Requests
    payload->request_ts_on = mainboard_status_api_is_request_set(MAINBOARD_STATUS_REQUEST_TS_ON);
    payload->request_ts_off = mainboard_status_api_is_request_set(MAINBOARD_STATUS_REQUEST_TS_OFF);
    payload->request_keep_ts_on = mainboard_status_api_is_request_set(MAINBOARD_STATUS_REQUEST_KEEP_TS_ON);
    payload->request_flash = mainboard_status_api_is_request_set(MAINBOARD_STATUS_REQUEST_FLASH);
    payload->request_balancing = mainboard_status_api_is_request_set(MAINBOARD_STATUS_REQUEST_BALANCING);

    // Conditions
    payload->condition_airn_close_commanded = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_AIRN_CLOSE_COMMANDED);
    payload->condition_airn_closed = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_AIRN_CLOSED);
    payload->condition_precharge_close_commanded = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_PRECHARGE_CLOSE_COMMANDED);
    payload->condition_precharge_closed = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_PRECHARGE_CLOSED);
    payload->condition_airp_close_commanded = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_AIRP_CLOSE_COMMANDED);
    payload->condition_airp_closed = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_AIRP_CLOSED);
    payload->condition_pack_balanced = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_PACK_BALANCED);
    payload->condition_ts_below_60v = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_TS_BELOW_60V);
    payload->condition_tsal_green = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_TSAL_GREEN);
    payload->condition_voltage_indicator_connected = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_VOLTAGE_INDICATOR_CONNECTED);
    payload->condition_precharge_complete = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_PRECHARGE_COMPLETE);
    payload->condition_plausible_state = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_PLAUSIBLE_STATE);
    payload->condition_plausible_state_filtered = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_PLAUSIBLE_STATE_FILTERED);
    payload->condition_plausible_state_persisted = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_PLAUSIBLE_STATE_PERSISTED);
    payload->condition_ams_fault_latched = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_AMS_FAULT_LATCHED);
    payload->condition_imd_fault_latched = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_IMD_FAULT_LATCHED);
    payload->condition_plausibility_fault_latched = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_PLAUSIBILITY_FAULT_LATCHED);
    payload->condition_external_fault_latched = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_EXTERNAL_FAULT_LATCHED);
    payload->condition_latch_reset_active = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_LATCH_RESET_ACTIVE);
    payload->condition_ams_cockpit_led_on = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_AMS_COCKPIT_LED_ON);
    payload->condition_imd_cockpit_led_on = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_IMD_COCKPIT_LED_ON);
    payload->condition_imd_ok = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_IMD_OK);
    payload->condition_sd_in_closed = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_SD_IN_CLOSED);
    payload->condition_sd_ams_node_closed = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_SD_AMS_NODE_CLOSED);
    payload->condition_sd_imd_node_closed = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_SD_IMD_NODE_CLOSED);
    payload->condition_sd_out_closed = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_SD_OUT_CLOSED);
    payload->condition_sd_end_closed = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_SD_END_CLOSED);
    payload->condition_mcu_5v_ok = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_MCU_5V_OK);
    payload->condition_probing_3v3_ok = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_PROBING_3V3_OK);
    payload->condition_handcart_connected = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_HANDCART_CONNECTED);
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_cellboard_errors_message(enum CellboardId cellboard, struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }
    if (cellboard >= CELLBOARD_COUNT) {
        return SERIALIZER_RC_INVALID_CELLBOARD;
    }

    prv_reset_message(message, cellboard_errors_frame_ids[cellboard]);

    const bit_flag16 errors = cellboards_monitor_api_get_errors(cellboard);
    const bit_flag16 open_wires = cellboards_monitor_api_get_open_wires(cellboard);
    struct CanPrimaryTsaccellboard1error *payload = &message->payload.tsaccellboard1error;

    payload->post = EAGLETRT_API_BIT_GET(errors, CELLBOARDS_MONITOR_ERROR_POST);
    payload->cell_undervoltage = EAGLETRT_API_BIT_GET(errors, CELLBOARDS_MONITOR_ERROR_CELL_UNDER_VOLTAGE);
    payload->cell_overvoltage = EAGLETRT_API_BIT_GET(errors, CELLBOARDS_MONITOR_ERROR_CELL_OVER_VOLTAGE);
    payload->cell_undertemperature = EAGLETRT_API_BIT_GET(errors, CELLBOARDS_MONITOR_ERROR_CELL_UNDER_TEMPERATURE);
    payload->cell_overtemperature = EAGLETRT_API_BIT_GET(errors, CELLBOARDS_MONITOR_ERROR_CELL_OVER_TEMPERATURE);
    payload->discharge_resistor_undertemperature = EAGLETRT_API_BIT_GET(errors, CELLBOARDS_MONITOR_ERROR_DISCHARGE_RESISTOR_UNDER_TEMPERATURE);
    payload->discharge_resistor_overtemperature = EAGLETRT_API_BIT_GET(errors, CELLBOARDS_MONITOR_ERROR_DISCHARGE_RESISTOR_OVER_TEMPERATURE);
    payload->can_communication = EAGLETRT_API_BIT_GET(errors, CELLBOARDS_MONITOR_ERROR_CAN_COMMUNICATION);
    payload->flash = EAGLETRT_API_BIT_GET(errors, CELLBOARDS_MONITOR_ERROR_FLASH);
    payload->bms_monitor_communication = EAGLETRT_API_BIT_GET(errors, CELLBOARDS_MONITOR_ERROR_BMS_MONITOR_COMMUNICATION);
    // Bit N is open wire N + 1
    payload->open_wire1 = EAGLETRT_API_BIT_GET(open_wires, 0U);
    payload->open_wire2 = EAGLETRT_API_BIT_GET(open_wires, 1U);
    payload->open_wire3 = EAGLETRT_API_BIT_GET(open_wires, 2U);
    payload->open_wire4 = EAGLETRT_API_BIT_GET(open_wires, 3U);
    payload->open_wire5 = EAGLETRT_API_BIT_GET(open_wires, 4U);
    payload->open_wire6 = EAGLETRT_API_BIT_GET(open_wires, 5U);
    payload->open_wire7 = EAGLETRT_API_BIT_GET(open_wires, 6U);
    payload->open_wire8 = EAGLETRT_API_BIT_GET(open_wires, 7U);
    payload->open_wire9 = EAGLETRT_API_BIT_GET(open_wires, 8U);
    payload->open_wire10 = EAGLETRT_API_BIT_GET(open_wires, 9U);
    payload->open_wire11 = EAGLETRT_API_BIT_GET(open_wires, 10U);
    payload->open_wire12 = EAGLETRT_API_BIT_GET(open_wires, 11U);
    payload->open_wire13 = EAGLETRT_API_BIT_GET(open_wires, 12U);
    return SERIALIZER_RC_OK;
}

// FEEDBACK

enum SerializerReturnCode serializer_api_get_feedback_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDFEEDBACK);

    struct CanPrimaryTsacmainboardfeedback *payload = &message->payload.tsacmainboardfeedback;
    // Raw command line readback: despite the "open" name these are high when the relay is commanded closed
    payload->airn_close_com = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_AIRN_CLOSE_COM) ? 1U : 0U;
    payload->precharge_close_com = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_PRECHARGE_CLOSE_COM) ? 1U : 0U;
    payload->airp_close_com = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_AIRP_CLOSE_COM) ? 1U : 0U;
    payload->airn_open_mec = feedback_api_get_analog_value(FEEDBACK_ANALOG_INDEX_AIRN_OPEN_MEC);
    payload->precharge_open_mec = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_PRECHARGE_OPEN_MEC) ? 1U : 0U;
    payload->airp_open_mec = feedback_api_get_analog_value(FEEDBACK_ANALOG_INDEX_AIRP_OPEN_MEC);
    payload->ts_less_than_60v = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_TS_LESS_THAN_60V) ? 1U : 0U;
    payload->plausible_state_latched = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_PLAUSIBLE_STATE_LATCHED) ? 1U : 0U;
    payload->plausible_state_persisted = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_PLAUSIBLE_STATE_PERSISTED) ? 1U : 0U;
    payload->plausible_state = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_PLAUSIBLE_STATE) ? 1U : 0U;
    payload->plausible_state_rc = feedback_api_get_analog_value(FEEDBACK_ANALOG_INDEX_PLAUSIBLE_STATE_RC);
    payload->ams_fault_cockpit_led = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_AMS_FAULT_COCKPIT_LED) ? 1U : 0U;
    payload->imd_fault_cockpit_led = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_IMD_FAULT_COCKPIT_LED) ? 1U : 0U;
    // There is no external fault cockpit LED feedback, the latch drives it
    payload->ext_fault_cockpit_led = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_EXT_FAULT_LATCHED) ? 1U : 0U;
    payload->tsal_green = feedback_api_get_analog_value(FEEDBACK_ANALOG_INDEX_TSAL_GREEN);
    return SERIALIZER_RC_OK;
}

// IMD

enum SerializerReturnCode serializer_api_get_imd_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDIMD);

    struct CanPrimaryTsacmainboardimd *payload = &message->payload.tsacmainboardimd;
    payload->status = prv_imd_status_to_can(sensing_api_get_imd_status());
    payload->frequency = sensing_api_get_imd_frequency();
    payload->duty_cycle = sensing_api_get_imd_duty_cycle();
    payload->ok = mainboard_status_api_get_condition(MAINBOARD_STATUS_CONDITION_IMD_OK) ? 1U : 0U;
    return SERIALIZER_RC_OK;
}

// INTERNAL VOLTAGES

enum SerializerReturnCode serializer_api_get_internal_voltages_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDVOLTAGEINFO);

    const struct InternalVoltagesInfo internal = internal_voltages_api_get_info();
    const struct VoltagesInfo cells = voltages_api_get_pack_info();
    struct CanPrimaryTsacmainboardvoltageinfo *payload = &message->payload.tsacmainboardvoltageinfo;
    payload->ts = internal.ts;
    payload->total = internal.pack;
    payload->cell_sum = cells.sum;
    payload->average = cells.average;
    payload->min = cells.min;
    payload->max = cells.max;
    return SERIALIZER_RC_OK;
}

// SHUTDOWN

enum SerializerReturnCode serializer_api_get_shutdown_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDSHUTDOWN);

    struct CanPrimaryTsacmainboardshutdown *payload = &message->payload.tsacmainboardshutdown;
    payload->interlock_tsac_voltage = feedback_api_get_analog_value(FEEDBACK_ANALOG_INDEX_SD_OUT);
    payload->ams_voltage = feedback_api_get_analog_value(FEEDBACK_ANALOG_INDEX_SD_AMS_FB);
    payload->imd_status = (uint8_t)prv_imd_status_to_can(sensing_api_get_imd_status());
    payload->imd_voltage = feedback_api_get_analog_value(FEEDBACK_ANALOG_INDEX_SD_IMD_FB);
    payload->airn_voltage = feedback_api_get_analog_value(FEEDBACK_ANALOG_INDEX_AIRN_OPEN_MEC);
    payload->airp_voltage = feedback_api_get_analog_value(FEEDBACK_ANALOG_INDEX_AIRP_OPEN_MEC);
    // The precharge feedback is digital, it is reported as the full scale of the shutdown circuit when high
    payload->precharge_voltage = feedback_api_get_digital_value(FEEDBACK_DIGITAL_INDEX_PRECHARGE_OPEN_MEC) ? SERIALIZER_PRECHARGE_HIGH_V : 0.F;
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_feedback_shutdown_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDFEEDBACKSHUTDOWN);

    struct CanPrimaryTsacmainboardfeedbackshutdown *payload = &message->payload.tsacmainboardfeedbackshutdown;
    payload->sd_in = feedback_api_get_analog_value(FEEDBACK_ANALOG_INDEX_SD_IN);
    payload->sd_end = feedback_api_get_analog_value(FEEDBACK_ANALOG_INDEX_SD_END);
    return SERIALIZER_RC_OK;
}

// TEMPERATURES

enum SerializerReturnCode serializer_api_get_temperatures_info_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDTEMPERATUREINFO);

    const struct TemperaturesInfo cells = temperatures_api_get_pack_cell_temperatures_info();
    struct CanPrimaryTsacmainboardtemperatureinfo *payload = &message->payload.tsacmainboardtemperatureinfo;
    payload->min = cells.min;
    payload->max = cells.max;
    payload->average = cells.average;
    payload->precharge = internal_temperatures_api_get_value(INTERNAL_TEMPERATURES_INDEX_PRECHARGE);
    payload->linear_regulator = internal_temperatures_api_get_value(INTERNAL_TEMPERATURES_INDEX_LINEAR_REGULATOR);
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_cellboard_temperatures_message(enum CellboardId cellboard, struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }
    if (cellboard >= CELLBOARD_COUNT) {
        return SERIALIZER_RC_INVALID_CELLBOARD;
    }

    prv_reset_message(message, temperatures_frame_ids[cellboard]);

    const uint8_t group = serializer_handler.temperatures_group[cellboard];
    serializer_handler.temperatures_group[cellboard] = (uint8_t)((group + 1U) % SERIALIZER_TEMPERATURES_GROUP_COUNT);

    // The last group can carry fewer temperatures than the others, the unused slots stay at 0
    float cells[SERIALIZER_TEMPERATURES_PER_GROUP] = { 0 };
    const size_t first = (size_t)group * SERIALIZER_TEMPERATURES_PER_GROUP;
    for (size_t i = 0U; i < SERIALIZER_TEMPERATURES_PER_GROUP && first + i < CELLBOARD_SEGMENT_TEMP_SENSOR_COUNT; ++i) {
        cells[i] = temperatures_api_get_cell_temperature(cellboard, (uint8_t)(first + i));
    }

    // The payload is packed and can be unaligned, copy it instead of writing it through a float pointer
    struct CanPrimaryTsaccellboard1temperature *payload = &message->payload.tsaccellboard1temperature;
    payload->group = group;
    memcpy(&payload->group_payload, cells, sizeof(cells));
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_cellboard_temperature_info_message(enum CellboardId cellboard, struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }
    if (cellboard >= CELLBOARD_COUNT) {
        return SERIALIZER_RC_INVALID_CELLBOARD;
    }

    prv_reset_message(message, cellboard_temperature_info_frame_ids[cellboard]);

    const struct TemperaturesInfo info = temperatures_api_get_cell_temperatures_info(cellboard);
    struct CanPrimaryTsaccellboard1temperatureinfo *payload = &message->payload.tsaccellboard1temperatureinfo;
    payload->min = info.min;
    payload->max = info.max;
    payload->average = info.average;
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_balancing_temperatures_message(enum CellboardId cellboard, struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }
    if (cellboard >= CELLBOARD_COUNT) {
        return SERIALIZER_RC_INVALID_CELLBOARD;
    }

    prv_reset_message(message, balancing_temperatures_frame_ids[cellboard]);

    float resistors[CELLBOARD_SEGMENT_DISCHARGE_TEMP_COUNT];
    for (size_t i = 0U; i < CELLBOARD_SEGMENT_DISCHARGE_TEMP_COUNT; ++i) {
        resistors[i] = temperatures_api_get_discharge_temperature(cellboard, (uint8_t)i);
    }

    // The payload is packed and can be unaligned, copy it instead of writing it through a float pointer
    memcpy(&message->payload.tsaccellboard1balancingtemperature, resistors, sizeof(resistors));
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_discharge_temperatures_info_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDDISCHARGETEMPERATUREINFO);

    const struct TemperaturesInfo info = temperatures_api_get_pack_discharge_temperatures_info();
    struct CanPrimaryTsacmainboarddischargetemperatureinfo *payload = &message->payload.tsacmainboarddischargetemperatureinfo;
    payload->min = info.min;
    payload->max = info.max;
    payload->average = info.average;
    return SERIALIZER_RC_OK;
}

// VERSION

enum SerializerReturnCode serializer_api_get_mainboard_version_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDVERSION);

    struct CanPrimaryTsacmainboardversion *payload = &message->payload.tsacmainboardversion;
    payload->major = MAINBOARD_VERSION_MAJOR;
    payload->minor = MAINBOARD_VERSION_MINOR;
    payload->patch = MAINBOARD_VERSION_PATCH;
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_mainboard_version_info_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDVERSIONINFO);

    struct CanPrimaryTsacmainboardversioninfo *payload = &message->payload.tsacmainboardversioninfo;
    payload->build_time = serializer_handler.build_time;
    // TODO: send the commit hash and the dirty flag once the build injects them
    payload->commit_hash = GIT_COMMIT;
    payload->dirty = GIT_DIRTY;
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_libcan_version_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDLIBCANVERSION);

    struct CanPrimaryTsacmainboardlibcanversion *payload = &message->payload.tsacmainboardlibcanversion;
    payload->major = (uint16_t)can_version_major;
    payload->minor = (uint16_t)can_version_minor;
    payload->patch = (uint16_t)can_version_patch;
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_libcan_version_info_message(struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }

    prv_reset_message(message, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDLIBCANVERSIONINFO);

    struct CanPrimaryTsacmainboardlibcanversioninfo *payload = &message->payload.tsacmainboardlibcanversioninfo;
    payload->generation_time = (uint32_t)can_generation_time;
    // TODO: send the libcan commit hash and dirty flag once can-version.h provides them
    payload->commit_hash = 0U;
    payload->dirty = 0U;
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_cellboard_version_message(enum CellboardId cellboard, struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }
    if (cellboard >= CELLBOARD_COUNT) {
        return SERIALIZER_RC_INVALID_CELLBOARD;
    }

    prv_reset_message(message, cellboard_version_frame_ids[cellboard]);

    const struct CellboardsMonitorVersion version = cellboards_monitor_api_get_version(cellboard, CELLBOARDS_MONITOR_VERSION_FIRMWARE);
    struct CanPrimaryTsaccellboard1version *payload = &message->payload.tsaccellboard1version;
    payload->major = version.major;
    payload->minor = version.minor;
    payload->patch = version.patch;
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_cellboard_version_info_message(enum CellboardId cellboard, struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }
    if (cellboard >= CELLBOARD_COUNT) {
        return SERIALIZER_RC_INVALID_CELLBOARD;
    }

    prv_reset_message(message, cellboard_version_info_frame_ids[cellboard]);

    const struct CellboardsMonitorVersion version = cellboards_monitor_api_get_version(cellboard, CELLBOARDS_MONITOR_VERSION_FIRMWARE);
    struct CanPrimaryTsaccellboard1versioninfo *payload = &message->payload.tsaccellboard1versioninfo;
    payload->build_time = version.time;
    payload->commit_hash = version.commit_hash;
    payload->dirty = version.dirty ? 1U : 0U;
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_cellboard_libcan_version_message(enum CellboardId cellboard, struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }
    if (cellboard >= CELLBOARD_COUNT) {
        return SERIALIZER_RC_INVALID_CELLBOARD;
    }

    prv_reset_message(message, cellboard_libcan_version_frame_ids[cellboard]);

    const struct CellboardsMonitorVersion version = cellboards_monitor_api_get_version(cellboard, CELLBOARDS_MONITOR_VERSION_LIBCAN);
    struct CanPrimaryTsaccellboard1libcanversion *payload = &message->payload.tsaccellboard1libcanversion;
    payload->major = version.major;
    payload->minor = version.minor;
    payload->patch = version.patch;
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_cellboard_libcan_version_info_message(enum CellboardId cellboard, struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }
    if (cellboard >= CELLBOARD_COUNT) {
        return SERIALIZER_RC_INVALID_CELLBOARD;
    }

    prv_reset_message(message, cellboard_libcan_version_info_frame_ids[cellboard]);

    const struct CellboardsMonitorVersion version = cellboards_monitor_api_get_version(cellboard, CELLBOARDS_MONITOR_VERSION_LIBCAN);
    struct CanPrimaryTsaccellboard1libcanversioninfo *payload = &message->payload.tsaccellboard1libcanversioninfo;
    payload->generation_time = version.time;
    payload->commit_hash = version.commit_hash;
    payload->dirty = version.dirty ? 1U : 0U;
    return SERIALIZER_RC_OK;
}

// VOLTAGES

enum SerializerReturnCode serializer_api_get_cellboard_voltage_info_message(enum CellboardId cellboard, struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }
    if (cellboard >= CELLBOARD_COUNT) {
        return SERIALIZER_RC_INVALID_CELLBOARD;
    }

    prv_reset_message(message, cellboard_voltage_info_frame_ids[cellboard]);

    const struct VoltagesInfo info = voltages_api_get_cellboard_info(cellboard);
    struct CanPrimaryTsaccellboard1voltageinfo *payload = &message->payload.tsaccellboard1voltageinfo;
    payload->total = info.sum;
    payload->average = info.average;
    payload->min = info.min;
    payload->max = info.max;
    return SERIALIZER_RC_OK;
}

enum SerializerReturnCode serializer_api_get_cellboard_voltages_message(enum CellboardId cellboard, struct SerializerMessage *message) {
    if (message == NULL) {
        return SERIALIZER_RC_NULL_POINTER;
    }
    if (cellboard >= CELLBOARD_COUNT) {
        return SERIALIZER_RC_INVALID_CELLBOARD;
    }

    prv_reset_message(message, voltages_frame_ids[cellboard]);

    const uint8_t group = serializer_handler.voltages_group[cellboard];
    serializer_handler.voltages_group[cellboard] = (uint8_t)((group + 1U) % SERIALIZER_VOLTAGES_GROUP_COUNT);

    float cells[SERIALIZER_VOLTAGES_PER_GROUP] = { 0 };
    const size_t first = (size_t)group * SERIALIZER_VOLTAGES_PER_GROUP;
    for (size_t i = 0U; i < SERIALIZER_VOLTAGES_PER_GROUP && first + i < CELLBOARD_SEGMENT_SERIES_COUNT; ++i) {
        cells[i] = voltages_api_get_value(cellboard, (uint8_t)(first + i));
    }

    // The payload is packed and can be unaligned, copy it instead of writing it through a float pointer
    struct CanPrimaryTsaccellboard1voltage *payload = &message->payload.tsaccellboard1voltage;
    payload->group = group;
    memcpy(&payload->group_payload, cells, sizeof(cells));
    return SERIALIZER_RC_OK;
}
