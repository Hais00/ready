/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef READY_REPORTS_PRIVATE_H
#define READY_REPORTS_PRIVATE_H
#include "ready_reports.h"
#include <math.h>
#include <stdlib.h>

ready_report_result ready_dualsense_input(ready_decoder *decoder, const uint8_t *report, size_t size);
ready_report_result ready_dualshock4_input(ready_decoder *decoder, const uint8_t *report, size_t size);
ready_report_result ready_xbox_input(ready_decoder *decoder, const uint8_t *report, size_t size);
ready_report_result ready_switch_input(ready_decoder *decoder, const uint8_t *report, size_t size);
size_t ready_switch_output(const ready_decoder *, ready_output_state *, const struct ready_input_feedback *, uint8_t *out);
size_t ready_dualsense_output(const ready_decoder *, ready_output_state *, const struct ready_input_feedback *, uint8_t *out);
size_t ready_dualshock4_output(const ready_decoder *, ready_output_state *, const struct ready_input_feedback *, uint8_t *out);
size_t ready_xbox_output(const ready_decoder *, ready_output_state *, const struct ready_input_feedback *, uint8_t *out);
#endif
