#pragma once

#include <pybind11/pybind11.h>

constexpr int kGarmentSolverApiVersion = 13;
// Increment when native behavior changes without changing the binding shape.
constexpr int kGarmentSolverNativeRevision = 465;
constexpr int kGarmentSolverSteamApiVersion = 2;

void registerGarmentSolverBindings(pybind11::module_& module);
