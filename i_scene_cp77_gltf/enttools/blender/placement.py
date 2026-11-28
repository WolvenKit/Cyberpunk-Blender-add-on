from __future__ import annotations

from mathutils import Matrix

from ...bartmoss.matrix import agreed_placement, flatten_matrix, placements_near
from ...blender.armature_bones import resolve_data_bone, same_bone_frame
from ...blender.collections import root_objects
from ...blender.entity.placement import resource_frame, store_resource_frame
from ...blender.entity.records import component_objects, quiet_records
from ...blender.entity.transforms import component_local_matrix, visual_scale_matrix
from ...blender.matrix import matrix_from_flat, object_world_matrix
from ...blender.red_transforms import transform_matrix
from ...entity.domain.document import (
    VEHICLE_SLOT_COMPONENTS,
    binding_of,
    binding_target,
    component_name,
    entry_bone,
    slot_entry,
)
from ...entity.model.edits import Binding, Placement
from ...redSpace.transforms import current_bone_model_transform_to_red


class PlacementError(ValueError):
    """A component whose placement the export can't write"""


def component_frame(objects, name: str):
    """The world frame objects place their component at now, or None where none of them records its frame"""
    try:
        return agreed_placement(
            object_world_matrix(obj) @ resource.inverted_safe()
            for obj in root_objects(objects)
            if (resource := resource_frame(obj)) is not None
        )
    except ValueError:
        raise PlacementError(
            f"{name}'s objects were moved apart; move them together, or apply the difference to their geometry"
        ) from None


def imported_frame(item):
    """The world frame the import or the panel gave a component, or None"""
    return matrix_from_flat(tuple(item.frame)) if item is not None and item.placed else None


def attachment_of(item):
    """The skin attachment a component was imported with, or None"""
    if item is None or not item.has_skin_attachment:
        return None
    return matrix_from_flat(tuple(item.skin_attachment))


def record_frames(item, objects, frame, imported=None) -> None:
    """Record objects as item's component, placed at imported or frame; one holding a game mesh keeps its frame in it"""
    inverse = frame.inverted_safe()
    for obj in objects:
        if resource_frame(obj) is None:
            store_resource_frame(obj, inverse @ object_world_matrix(obj))
    with quiet_records():
        item.frame = flatten_matrix(frame if imported is None else imported).tolist()
        item.placed = True


class AppearancePlacements:
    """Where an appearance's components sit now, as the game's parent bindings and local transforms"""

    def __init__(
        self, item_of, app, ent, appearance: str, armature, names, bindings, skins
    ):
        # item_of: a component's record by its current name; names: each component's current name by its source
        # name, an added one's by its own; bindings: the binding each component exports with, and skins: the skin
        # targets, naming components the same way.
        self.item_of = item_of
        self.armature = armature
        self.names = dict(names)
        self.bindings = dict(bindings)
        self.skins = frozenset(skins)
        self.components = {}
        for pair in app.components(appearance):
            self.components.setdefault(
                component_name(pair.listed), (pair.listed, app.handles)
            )
        for component in ent.root_components():
            self.components.setdefault(
                component_name(component), (component, ent.handles)
            )
        self.targets = {name: found[0] for name, found in self.components.items()}
        for name in self.names:
            self.targets.setdefault(name, {})
        self.worlds = {}
        self.placements = {}
        self.resolving = set()

    def placement(self, name: str) -> Placement | None:
        """The component's placement once it moved in Blender or was added there, or None while the game's holds"""
        self._worlds(name)
        return self.placements.get(name)

    def _worlds(self, name: str):
        """The component's world frame as imported (None when added in Blender) and now, or None without placed objects"""
        if name in self.worlds:
            return self.worlds[name]
        if name in self.resolving:
            raise PlacementError(f"{name} is bound to itself through its parents")
        self.resolving.add(name)
        try:
            result = self._compute(name)
        finally:
            self.resolving.discard(name)
        self.worlds[name] = result
        return result

    def _compute(self, name: str):
        item = self.item_of(self.names.get(name, name))
        objects = component_objects(item) if item is not None else ()
        now = component_frame(objects, name)
        # The skin attachment comes after localTransform, so placements are worked out without it.
        attachment = attachment_of(item)
        detach = Matrix.Identity(4) if attachment is None else attachment.inverted_safe()
        if now is not None:
            now = now @ detach
        found = self.components.get(name)
        if now is None:
            return None if found is None else self._unplaced(name, *found)
        if found is None:
            return self._place(
                name, now, self.bind_frame(name, self.bindings.get(name))
            )
        component, handles = found
        imported = imported_frame(item)
        if imported is None:
            return None
        imported = imported @ detach
        scale = visual_scale_matrix(component) or Matrix.Identity(4)
        world_imported = imported @ scale.inverted_safe()
        parent_imported = (
            world_imported @ component_local_matrix(component).inverted_safe()
        )
        source = binding_of(component, handles)
        binding = self.bindings.get(name, source)
        if binding != source:
            return self._place(
                name, now, self.bind_frame(name, binding), world_imported
            )
        parent_now = self._unchanged_frame(name, binding, parent_imported)
        if placements_near(parent_now, parent_imported) and placements_near(
            now, imported
        ):
            return world_imported, world_imported
        return self._place(name, now, parent_now, world_imported)

    def _unplaced(self, name: str, component: dict, handles):
        """A component without objects of its own: where its binding and localTransform put it, as imported and now"""
        binding = self.bindings.get(name, binding_of(component, handles))
        local = component_local_matrix(component)
        kind = self._kind(name, binding)
        if kind == "component":
            worlds = self._worlds(binding.target)
            if worlds is None or worlds[0] is None:
                return None
            return worlds[0] @ local, worlds[1] @ local
        try:
            frame = self._bone_frame(name, binding, kind)
        except PlacementError:
            return None
        return frame @ local, frame @ local

    def _place(self, name: str, now, parent_now, world_imported=None):
        position, orientation, visual = (parent_now.inverted_safe() @ now).decompose()
        self.placements[name] = Placement(
            tuple(position), tuple(orientation), tuple(visual)
        )
        return world_imported, parent_now @ Matrix.LocRotScale(
            position, orientation, None
        )

    def _kind(self, name: str, binding: Binding | None) -> str:
        if binding is None:
            # A skin target without a parent binding follows its skinning source, the rig.
            return "rig" if name in self.skins and self.armature is not None else "none"
        kind = binding_target(binding.target, self.targets, self._has_bone)
        if (
            kind == "component"
            and binding.slot
            and slot_entry(self.targets[binding.target], binding.slot) is not None
        ):
            return "slot"
        return kind

    def _has_bone(self, name: str) -> bool:
        return (
            self.armature is not None
            and resolve_data_bone(self.armature, name) is not None
        )

    def _unchanged_frame(self, name: str, binding: Binding | None, parent_imported):
        """The frame a binding unchanged since import puts the component under now"""
        kind = self._kind(name, binding)
        if kind == "component":
            worlds = self._worlds(binding.target)
            if worlds is None or worlds[0] is None:
                return parent_imported
            return parent_imported @ worlds[0].inverted_safe() @ worlds[1]
        try:
            frame = self._bone_frame(name, binding, kind)
        except PlacementError:
            return parent_imported
        # Blender keeps bones in single precision; a bone frame differing only by that is the one the import used.
        return parent_imported if same_bone_frame(frame, parent_imported) else frame

    def bind_frame(self, name: str, binding: Binding | None) -> Matrix:
        """The world frame binding puts the component under now"""
        kind = self._kind(name, binding)
        if kind == "unresolved":
            raise PlacementError(
                f"{name} attaches to {binding.target}, which isn't a component of its appearance"
            )
        if kind != "component":
            return self._bone_frame(name, binding, kind)
        worlds = self._worlds(binding.target)
        if worlds is None:
            raise PlacementError(
                f"{name} can't be placed under {binding.target}, which has no placed objects in Blender"
            )
        return worlds[1]

    def _bone_frame(self, name: str, binding: Binding | None, kind: str) -> Matrix:
        if kind in ("none", "unresolved"):
            return Matrix.Identity(4)
        if self.armature is None:
            raise PlacementError(
                f"{name} attaches to the rig, and the appearance has none"
            )
        rig = object_world_matrix(self.armature)
        if kind == "rig":
            return rig
        if kind == "bone":
            return rig @ self._bone(name, binding.target)
        owner = (
            self.targets[binding.target] if kind == "slot" else self._vehicle_slots()
        )
        entry = slot_entry(owner, binding.slot)
        if entry is None:
            raise PlacementError(
                f"{name} attaches to slot {binding.slot}, which {binding.target} doesn't have"
            )
        return (
            rig
            @ self._bone(name, entry_bone(entry, binding.slot))
            @ transform_matrix(entry)
        )

    def _bone(self, name: str, bone_name: str) -> Matrix:
        bone = resolve_data_bone(self.armature, bone_name) if bone_name else None
        if bone is None:
            raise PlacementError(
                f"{name} attaches to bone {bone_name or '(none)'}, which the appearance's rig doesn't have"
            )
        return Matrix(current_bone_model_transform_to_red(bone.matrix_local).tolist())

    def _vehicle_slots(self) -> dict:
        return next(
            (
                component
                for name, (component, _handles) in self.components.items()
                if name in VEHICLE_SLOT_COMPONENTS and component.get("slots")
            ),
            {},
        )
