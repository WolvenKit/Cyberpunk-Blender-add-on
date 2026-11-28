import bpy

from ..blender.entity.records import set_record_listeners
from ..core.registration import RegistrationLedger
from .handlers.property_updates import field_changed, rig_changed
from .handlers.selection_sync import on_depsgraph_update, reset_selection_sync
from .handlers.ui_refresh import cancel_refresh
from .operators import ENTITY_OPERATOR_CLASSES
from .properties import ENTITY_PROPERTY_CLASSES, CP77EntityToolsState
from .runtime.documents import clear_source_documents
from .runtime.scene_cache import clear_entity_caches
from .runtime.updates import updates_suspended
from .ui import ENTITY_UI_CLASSES
from .ui.lists import forget_list_depths

_CLASSES = (*ENTITY_PROPERTY_CLASSES, *ENTITY_OPERATOR_CLASSES, *ENTITY_UI_CLASSES)
_LEDGER = RegistrationLedger("enttools")


def _field_changed(context, item, field):
    if not updates_suspended():
        field_changed(context, item, field)


def _rig_changed(context, record):
    if not updates_suspended():
        rig_changed(context, record)


def register_enttools():
    if _LEDGER.active:
        return
    try:
        _LEDGER.register_classes(_CLASSES)
        set_record_listeners(field_changed=_field_changed, rig_changed=_rig_changed)
        _LEDGER.add_cleanup("entity record listeners", set_record_listeners)
        _LEDGER.add_property(
            bpy.types.Scene,
            "cp77_entity_tools",
            bpy.props.PointerProperty(type=CP77EntityToolsState),
        )
        _LEDGER.add_handler(bpy.app.handlers.depsgraph_update_post, on_depsgraph_update)
        _LEDGER.add_handler(bpy.app.handlers.load_pre, reset_selection_sync)
        _LEDGER.add_handler(bpy.app.handlers.load_pre, forget_list_depths)
        _LEDGER.add_cleanup("component list depths", forget_list_depths)
        for handlers in (
            bpy.app.handlers.load_pre,
            bpy.app.handlers.undo_post,
            bpy.app.handlers.redo_post,
        ):
            _LEDGER.add_handler(handlers, clear_entity_caches)
        _LEDGER.add_cleanup("entity scene caches", clear_entity_caches)
        _LEDGER.add_cleanup("entity documents", clear_source_documents)
        _LEDGER.add_cleanup("entity panel refresh", cancel_refresh)
        _LEDGER.add_cleanup("entity selection sync", reset_selection_sync)
    except Exception:
        _LEDGER.cleanup()
        raise


def unregister_enttools():
    _LEDGER.cleanup_or_raise()
