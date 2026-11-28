from __future__ import annotations

import re
from typing import Any

from ....assetio.handles import HandleIndex, reference_counts
from ....bartmoss.vehicle import STANDARD_GRAVITY
from .schema.defaults import schema_resource_path

DANGLE_NODE_TYPE = "animAnimNode_Dangle"
DRAG_NODE_TYPE = "animAnimNode_Drag"
DYNG_TYPE = "animDangleConstraint_SimulationDyng"
CONSTRAINT_MULTI_TYPE = "animDyngConstraintMulti"
# The Drag fields the Dangle editor sets, and the two that name bones.
DRAG_FIELDS = (
    "sourceBone",
    "outTargetBone",
    "simulationFps",
    "sourceSpeedMultiplier",
    "hasOvershoot",
    "overshootDetectionMinSpeed",
    "overshootDetectionMaxSpeed",
    "overshootDuration",
    "useSteps",
    "stepsTargetSpeedMultiplier",
    "timeBetweenSteps",
    "timeInStep",
)
DRAG_BONE_FIELDS = DRAG_FIELDS[:2]
_PATH_TOKEN = re.compile(r"([^.\[\]]+)|\[(\d+)\]")


def authored_simulation(simulation_handle_id: str, constraint_handle_id: str) -> dict:
    return {
        "HandleId": str(simulation_handle_id),
        "Data": {
            "$type": DYNG_TYPE,
            "alpha": 1.0,
            "collisionRoundedShapes": [],
            "dangleAltersTransformsOfItsChildren": 0,
            "debugDrawingEnabled": 0,
            "drawDebugAxis": 1,
            "drawDebugCollisionCapsule": 1,
            "drawDebugCollisionShapes": 1,
            "drawDebugConstraint": 1,
            "drawDebugText": 1,
            "dyngConstraint": {
                "HandleId": str(constraint_handle_id),
                "Data": {"$type": CONSTRAINT_MULTI_TYPE, "innerConstraints": []},
            },
            "HACK_checkDangleTeleport": 0,
            "jsonCollisionShapes": {
                "DepotPath": schema_resource_path(),
                "Flags": "Default",
            },
            "jsonCollisionShapesLoadedSuccessfully": 1,
            "parentRotationAltersTransformsOfDangleAndItsChildren": 0,
            "parentRotationAltersTransformsOfNonDanglesAndItsChildren": 0,
            "particlesContainer": {
                "$type": "animDyngParticlesContainer",
                "externalForceWS": {"$type": "Vector3", "X": 0.0, "Y": 0.0, "Z": 0.0},
                "externalForceWsLink": {"$type": "animVectorLink", "node": None},
                "gravityWS": STANDARD_GRAVITY,
                "particles": [],
            },
            "rotateParentToLookAtDangle": 1,
            "solverIterations": 1,
            "substepTime": 0.01,
        },
    }


def write_at_path(wrapper: dict, json_path: str, value: Any) -> tuple[bool, bool]:
    """Write value into a Dangle constraint at json_path, saying whether it was written and whether through a shared constraint"""
    target = wrapper.get("Data") if isinstance(wrapper, dict) else None
    if not isinstance(target, dict):
        return False, False
    handles = HandleIndex.build(wrapper)
    referenced = reference_counts(wrapper)
    tokens = [name or int(index) for name, index in _PATH_TOKEN.findall(json_path)]
    shared = False
    for position, token in enumerate(tokens):
        last = position == len(tokens) - 1
        if isinstance(target, dict) and token == "Data":
            if "HandleRefId" in target:
                # A place sharing a constraint holds a reference; the edit goes to the one definition.
                target, shared = handles.resolve(target), True
                if last or not target:
                    return False, False
                continue
            shared = shared or str(target.get("HandleId", "")) in referenced
        if isinstance(token, int):
            found = isinstance(target, list) and token < len(target)
        else:
            found = isinstance(target, dict) and token in target
        if not found:
            return False, False
        if last:
            target[token] = value
        else:
            target = target[token]
    return True, shared


def rename_bones(value: Any, renames: dict[str, str]) -> bool:
    """Rename the bones value's transform indices name, in place"""
    changed = False
    if isinstance(value, dict):
        name = value.get("name")
        if (
            value.get("$type") == "animTransformIndex"
            and isinstance(name, dict)
            and name.get("$value") in renames
        ):
            name["$value"] = renames[name["$value"]]
            changed = True
        for item in value.values():
            changed = rename_bones(item, renames) or changed
    elif isinstance(value, list):
        for item in value:
            changed = rename_bones(item, renames) or changed
    return changed
