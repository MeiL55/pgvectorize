/*
 * Copyright 2025 CS4440 Staff
 */
#pragma once

extern "C" {
#include "postgres.h"
#include "nodes/extensible.h"
}

extern const CustomScanMethods  devec_cscan_methods;
extern const CustomExecMethods  devec_exec_methods;
