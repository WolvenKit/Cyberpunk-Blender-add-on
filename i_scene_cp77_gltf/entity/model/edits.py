from __future__ import annotations

from dataclasses import dataclass


@dataclass(frozen=True, slots=True)
class ComponentKey:
    """A component of the source appearance"""

    name: str
    cruid: str


@dataclass(frozen=True, slots=True)
class Binding:
    """What a component attaches to"""

    target: str
    slot: str = ""


@dataclass(frozen=True, slots=True)
class Placement:
    """A component's localTransform as the game holds it (position, orientation w x y z) and its visualScale"""

    position: tuple[float, float, float]
    orientation: tuple[float, float, float, float]
    scale: tuple[float, float, float]


@dataclass(frozen=True, slots=True)
class ComponentEdit:
    """A mesh component as it should be exported"""

    key: ComponentKey | None
    template: ComponentKey | None
    name: str
    enabled: bool
    type_key: str
    mesh: str
    mesh_appearance: str
    chunk_mask: int
    attach: Binding | None
    skin: str
    placement: Placement | None = None


@dataclass(frozen=True, slots=True)
class LightEdit:
    """A light component's game settings as its light holds them, and its placement once moved"""

    key: ComponentKey
    settings: tuple[tuple[str, object], ...]
    placement: Placement | None = None


@dataclass(frozen=True, slots=True)
class AppearanceEdit:
    """One appearance as it should be exported"""

    name: str
    source_name: str
    entry_name: str
    components: tuple[ComponentEdit, ...]
    removed: frozenset[ComponentKey]
    lights: tuple[LightEdit, ...] = ()
    app_path: str = ""
    app_depot: str = ""


@dataclass(frozen=True, slots=True)
class EntityEdit:
    """The entity as it should be exported: its appearances, each with its own .app, and its own components"""

    ent_path: str
    appearances: tuple[AppearanceEdit, ...]
    # (source .app depot path, appearance name) of each imported appearance that leaves its .app
    removed_appearances: frozenset[tuple[str, str]]
    default_appearance: str
    components: tuple[ComponentEdit, ...] = ()
    removed_components: frozenset[ComponentKey] = frozenset()
    lights: tuple[LightEdit, ...] = ()


@dataclass(frozen=True, slots=True)
class ExportTarget:
    ent_path: str
    # Each source .app path with the path its edited copy is written to.
    app_paths: tuple[tuple[str, str], ...]
    overwrite: bool
    all_appearances: bool


@dataclass(frozen=True, slots=True)
class ValidationIssue:
    appearance: str
    component: str
    message: str
