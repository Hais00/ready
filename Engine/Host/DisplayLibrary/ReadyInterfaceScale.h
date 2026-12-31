// SPDX-License-Identifier: GPL-3.0-only
// Pixels of the monitor per Ready point. The launcher chooses the value
// (InterfaceScale.swift, Docs/INTERFACE_SCALE.md). These are its limits.
#pragma once

inline bool readyInterfaceScale(double value) { return value >= 0.5 && value <= 8; }
