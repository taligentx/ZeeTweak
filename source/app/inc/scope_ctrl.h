// Remote oscilloscope & signal generator control (0x15 / 0x95)

#ifndef SCOPE_CTRL_H
#define SCOPE_CTRL_H

#include <stdint.h>

#define SCOPE_STATE_LEN           32u

/* 0x15 SCOPE_CTRL opcodes */
#define SCOPE_OP_QUERY            0x00u
#define SCOPE_OP_SET_TIMEBASE     0x01u
#define SCOPE_OP_SET_VDIV         0x02u
#define SCOPE_OP_SET_CHANNEL      0x03u
#define SCOPE_OP_SET_VERT_OFFSET  0x04u
#define SCOPE_OP_SET_TRIGGER      0x05u
#define SCOPE_OP_SET_TRIG_LEVEL   0x06u
#define SCOPE_OP_SET_RUN_STATE    0x07u
#define SCOPE_OP_ACTION           0x08u
#define SCOPE_OP_SET_SIGGEN       0x09u

/* SCOPE_OP_SET_CHANNEL mask bits */
#define SCOPE_CH_MASK_ENABLE      0x01u
#define SCOPE_CH_MASK_COUPLING    0x02u
#define SCOPE_CH_MASK_PROBE       0x04u
#define SCOPE_CH_MASK_BW20M       0x08u
#define SCOPE_CH_MASK_RESERVED    0xF0u

/* SCOPE_OP_SET_TRIGGER mask bits */
#define SCOPE_TRIG_MASK_SOURCE    0x01u
#define SCOPE_TRIG_MASK_MODE      0x02u
#define SCOPE_TRIG_MASK_EDGE      0x04u
#define SCOPE_TRIG_MASK_LEVELMODE 0x08u
#define SCOPE_TRIG_MASK_RESERVED  0xF0u

/* SCOPE_OP_SET_TRIG_LEVEL modes */
#define SCOPE_TRIG_LVL_PIXELS     0x00u
#define SCOPE_TRIG_LVL_UV         0x01u

/* SCOPE_OP_ACTION IDs */
#define SCOPE_ACT_AUTO            0x01u
#define SCOPE_ACT_CENTER_CH1      0x02u
#define SCOPE_ACT_CENTER_CH2      0x03u
#define SCOPE_ACT_TRIG_50PCT      0x04u

/* SCOPE_OP_SET_SIGGEN mask bits */
#define SCOPE_SG_MASK_ENABLE      0x01u
#define SCOPE_SG_MASK_PATTERN     0x02u
#define SCOPE_SG_MASK_DUTY        0x04u
#define SCOPE_SG_MASK_FREQ        0x08u
#define SCOPE_SG_MASK_RESERVED    0xF0u

/* 0x95 SCOPE_STATE flags byte (offset 3) */
#define SCOPE_ST_FLAG_CH2         0x01u
#define SCOPE_ST_FLAG_TRIG_MANUAL 0x02u
#define SCOPE_ST_FLAG_ROLL        0x04u
#define SCOPE_ST_FLAG_ZOOM        0x08u
#define SCOPE_ST_FLAG_MENU_OPEN   0x10u
#define SCOPE_ST_FLAG_CH1_BW20M   0x20u
#define SCOPE_ST_FLAG_CH2_BW20M   0x40u
#define SCOPE_ST_FLAG_SIGGEN_EN   0x80u

/* 0x95 SCOPE_STATE trigFlags byte (offset 9) */
#define SCOPE_ST_TRIG_SRC_CH2     0x01u
#define SCOPE_ST_TRIG_MODE_NORM   0x02u
#define SCOPE_ST_TRIG_EDGE_FALL   0x04u
#define SCOPE_ST_SIGGEN_CUSTOM    0x08u

/* Returns FRAME_OK on success, or a FRAME_* error code (FRAME_BAD_PARAM / FRAME_BUSY). */
uint8_t scope_ctrl_apply(const uint8_t *payload, uint16_t len);
void scope_ctrl_snapshot(uint8_t out[SCOPE_STATE_LEN]);

#endif
