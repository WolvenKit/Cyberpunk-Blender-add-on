from __future__ import annotations

from collections.abc import Callable
from dataclasses import dataclass
from typing import Any

import bpy

from ....blender.entity.placement import store_resource_frame
from ....blender.mesh_appearances import MATERIALS_NOT_BUILT_KEY, materials_built
from ....blender.transactions import track_created_datablock
from ....core.log import get_logger
from ....entity.domain.entity_data import component_name
from ..policy import (
    APPEARANCE_PROXY_COMPONENT_TYPES,
    MESH_COMPONENT_TYPES,
    STATIC_OCCLUDER_COMPONENT_TYPES,
)
from ..records import record_component

_LOG = get_logger(__name__)


def _copy_master_collection(
    group_name,
    source_objects,
    *,
    component_name_value,
    mesh_path,
    component_enabled,
    remap_references,
):
    collection = track_created_datablock(
        "collections",
        bpy.data.collections.new(group_name),
    )
    copied_objects = []
    object_copy_map = {}
    link_object = collection.objects.link
    hide_disabled = not component_enabled
    for source in source_objects:
        obj = track_created_datablock("objects", source.copy())
        object_copy_map[source] = obj
        copied_objects.append(obj)
        link_object(obj)
        obj["sourcePath"] = mesh_path
        if hide_disabled:
            obj.hide_viewport = True
            obj.hide_render = True
        if obj.type == "ARMATURE":
            obj.hide_viewport = True
    remap_references(copied_objects, object_copy_map)
    return collection, copied_objects


@dataclass(frozen=True, slots=True)
class EntityStaticMeshOperations:
    """Shared operations required by the static-mesh service"""

    component_mesh_info: Callable[[dict], tuple]
    resolve_master_group: Callable[..., tuple]
    master_group_plan: Callable[..., Any]
    master_group_submesh_indexes: Callable[..., tuple]
    get_group: Callable[..., tuple]
    is_excluded_mesh: Callable[[str, str, str, set[str]], bool]
    remap_copied_object_references: Callable[[list[Any], dict[Any, Any]], None]
    component_is_zero_mask_culled: Callable[[dict], bool]
    chunk_mask_value: Callable[[dict], int | None]
    submesh_index_for_object: Callable[[Any], int | None]
    visual_scale_matrix: Callable[[dict], Any]
    configure_child_of_constraint: Callable[[Any, Any, str], Any]


class _EntityMeshServiceBase:
    """The steps static and skinned mesh components share: copy the master, place its objects, hide masked chunks"""

    __slots__ = ()
    label = "mesh"

    def _skip(self, reason, message=""):
        self.last_skip_reason = reason
        if message and message not in self.warnings:
            self.warnings.append(message)

    def _plan_objects(self, plan):
        return plan.objects, plan.root_flags, plan.resource_matrices

    def _submesh_indexes(self, group):
        return self.operations.master_group_submesh_indexes(
            group, self.operations.submesh_index_for_object
        )

    def _skin_record(self, component) -> dict:
        return {}

    def _live_binding(self, component):
        return None

    def _copied(self, copied_objects, attachment, collection) -> None:
        return None

    def execute(self, component):
        self.last_skip_reason = ""
        operations = self.operations
        if operations.component_is_zero_mask_culled(component):
            return self._skip("zero_chunk_mask")

        comp_name = component_name(component)
        depot_path, meshname, meshpath, mesh_appearance, component_enabled = (
            operations.component_mesh_info(component)
        )
        if not meshname or not meshpath:
            return self._skip("missing_mesh_resource")
        if operations.is_excluded_mesh(
            depot_path,
            meshpath,
            meshname,
            self.excluded_meshes,
        ):
            return self._skip("excluded_mesh")

        new = None
        hide_disabled = not component_enabled
        try:
            group, group_name = operations.resolve_master_group(
                meshpath,
                mesh_appearance,
                self.masters,
                operations.get_group,
            )
            copied_objects = []
            copied_root_flags = ()
            resource_matrices = ()
            if group:
                source_objects, copied_root_flags, resource_matrices = (
                    self._plan_objects(operations.master_group_plan(group))
                )
                new, copied_objects = _copy_master_collection(
                    group_name,
                    source_objects,
                    component_name_value=comp_name,
                    mesh_path=meshpath,
                    component_enabled=component_enabled,
                    remap_references=operations.remap_copied_object_references,
                )
            if new is None:
                _LOG.error(
                    "Entity mesh master collection not found after import: %s", meshname
                )
                return self._skip(
                    "master_collection_missing",
                    f"Entity {self.label} master not found for {comp_name}: {meshpath}",
                )

            resolved_matrix, _bind, _slot, _binding_type, _ = (
                self.transform_resolver.resolve_component_matrix(component)
            )
            component_scale = operations.visual_scale_matrix(component)
            if component_scale is not None:
                resolved_matrix = resolved_matrix @ component_scale

            live_binding = self._live_binding(component)
            skin = self._skin_record(component)
            animator_target = self.transform_animators.target_for_component(component)
            chunk_mask = operations.chunk_mask_value(component)
            if chunk_mask is not None:
                copied_submesh_indexes = self._submesh_indexes(group)
            else:
                copied_submesh_indexes = (None,) * len(copied_objects)
            for obj, is_root, submesh_index, resource_matrix in zip(
                copied_objects,
                copied_root_flags,
                copied_submesh_indexes,
                resource_matrices,
            ):
                store_resource_frame(obj, resource_matrix)

                if chunk_mask is not None:
                    if submesh_index is not None:
                        hidden = hide_disabled or not bool(
                            (chunk_mask >> submesh_index) & 1
                        )
                        obj.hide_viewport = hidden
                        obj.hide_render = hidden
                elif hide_disabled:
                    obj.hide_viewport = True
                    obj.hide_render = True

                if not is_root:
                    continue

                obj.matrix_world = resolved_matrix @ resource_matrix
                if live_binding is not None and animator_target is None:
                    operations.configure_child_of_constraint(obj, *live_binding)
                if animator_target is not None:
                    self.transform_animators.add_binding(obj, animator_target)

            self._copied(copied_objects, skin.get("skin_attachment"), new)

            if copied_objects:
                new["meshPath"] = depot_path
                new["meshAppearance"] = mesh_appearance
                new["sourcePath"] = meshpath
                # A master imported without materials leaves the component's mesh waiting for Build Materials too.
                if not materials_built(group):
                    new[MATERIALS_NOT_BUILT_KEY] = True

            self.entity_collection.children.link(new)
            record_component(
                self.entity_collection,
                component,
                mesh_collection=new,
                frame=resolved_matrix,
                **skin,
            )
            return new

        except Exception as error:
            error.add_note(
                f"While importing entity {self.label} {meshname} ({meshpath})"
            )
            raise


class EntityStaticMeshService(_EntityMeshServiceBase):
    """Execute non-skinned mesh components for one entity appearance"""

    __slots__ = (
        "appearance_name",
        "entity_collection",
        "excluded_meshes",
        "last_skip_reason",
        "masters",
        "operations",
        "transform_animators",
        "transform_resolver",
        "warnings",
    )

    def __init__(
        self,
        *,
        entity_collection,
        appearance_name,
        masters,
        excluded_meshes,
        transform_resolver,
        transform_animators,
        operations: EntityStaticMeshOperations,
        warnings: list[str],
    ):
        self.entity_collection = entity_collection
        self.appearance_name = appearance_name
        self.masters = masters
        self.excluded_meshes = excluded_meshes
        self.transform_resolver = transform_resolver
        self.transform_animators = transform_animators
        self.operations = operations
        self.warnings = warnings
        self.last_skip_reason = ""

    def _live_binding(self, component):
        target, subtarget, _attachment_type = (
            self.transform_resolver.resolve_dynamic_attachment(component)
        )
        return None if target is None else (target, subtarget)


@dataclass(frozen=True, slots=True)
class EntitySkinnedMeshOperations:
    """Operations required by the skinned-mesh service"""

    component_mesh_info: Callable[[dict], tuple]
    resolve_master_group: Callable[..., tuple]
    master_group_plan: Callable[..., Any]
    master_group_submesh_indexes: Callable[..., tuple]
    get_group: Callable[..., tuple]
    is_excluded_mesh: Callable[[str, str, str, set[str]], bool]
    remap_copied_object_references: Callable[[list[Any], dict[Any, Any]], None]
    component_is_zero_mask_culled: Callable[[dict], bool]
    chunk_mask_value: Callable[[dict], int | None]
    submesh_index_for_object: Callable[[Any], int | None]
    visual_scale_matrix: Callable[[dict], Any]
    bind_skinned_objects_to_rig: Callable[[list[Any], Any], None]


class EntitySkinnedMeshService(_EntityMeshServiceBase):
    """Execute components whose resolved skinning binding is active"""

    label = "skinned mesh"
    __slots__ = (
        "appearance_name",
        "component_skin_placement_info",
        "entity_collection",
        "excluded_meshes",
        "last_skip_reason",
        "masters",
        "operations",
        "rig",
        "transform_animators",
        "transform_resolver",
        "warnings",
    )

    def __init__(
        self,
        *,
        entity_collection,
        appearance_name,
        masters,
        excluded_meshes,
        transform_resolver,
        transform_animators,
        rig,
        component_skin_placement_info,
        operations: EntitySkinnedMeshOperations,
        warnings: list[str],
    ):
        self.entity_collection = entity_collection
        self.appearance_name = appearance_name
        self.masters = masters
        self.excluded_meshes = excluded_meshes
        self.transform_resolver = transform_resolver
        self.transform_animators = transform_animators
        self.rig = rig
        self.component_skin_placement_info = component_skin_placement_info
        self.operations = operations
        self.warnings = warnings
        self.last_skip_reason = ""

    def _plan_objects(self, plan):
        return (
            plan.non_armature_objects,
            plan.non_armature_root_flags,
            plan.non_armature_resource_matrices,
        )

    def _submesh_indexes(self, group):
        return self.operations.master_group_submesh_indexes(
            group, self.operations.submesh_index_for_object, exclude_armatures=True
        )

    def _skin_record(self, component) -> dict:
        root_bone, _status = self.component_skin_placement_info.get(
            id(component), ("", "not_applicable")
        )
        return {
            "skin_attachment": self.transform_resolver.component_skin_placements.get(
                id(component)
            ),
            "skin_root_bone": root_bone,
        }

    def _copied(self, copied_objects, attachment, collection) -> None:
        self.operations.bind_skinned_objects_to_rig(
            copied_objects, self.rig, attachment=attachment, collection=collection
        )


class EntityMeshService:
    """Route mesh components while enforcing optional component policies"""

    __slots__ = (
        "include_occluders",
        "include_proxies",
        "last_route",
        "last_skip_reason",
        "skinned",
        "static",
        "uses_skinning",
    )

    def __init__(
        self,
        static,
        skinned,
        uses_skinning,
        *,
        include_occluders=False,
        include_proxies=False,
    ):
        self.static = static
        self.skinned = skinned
        self.uses_skinning = uses_skinning
        self.include_occluders = bool(include_occluders)
        self.include_proxies = bool(include_proxies)
        self.last_route = ""
        self.last_skip_reason = ""

    def execute(self, component):
        self.last_route = ""
        self.last_skip_reason = ""
        component_type = component.get("$type") if isinstance(component, dict) else ""
        if (
            component_type in STATIC_OCCLUDER_COMPONENT_TYPES
            and not self.include_occluders
        ):
            self.last_route = "static"
            self.last_skip_reason = "occluders_disabled"
            return None
        if (
            component_type in APPEARANCE_PROXY_COMPONENT_TYPES
            and not self.include_proxies
        ):
            self.last_route = "static"
            self.last_skip_reason = "appearance_proxies_disabled"
            return None

        service = self.skinned if self.uses_skinning(component) else self.static
        self.last_route = "skinned" if service is self.skinned else "static"
        result = service.execute(component)
        self.last_skip_reason = getattr(service, "last_skip_reason", "")
        return result


class EntityMeshHandler:
    component_types = MESH_COMPONENT_TYPES

    def execute(self, component, context):
        return context.meshes.execute(component)
