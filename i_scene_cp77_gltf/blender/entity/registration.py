import bpy

from ...core.registration import RegistrationLedger
from .records import RECORD_CLASSES, CP77AppearanceRecord, CP77EntityRecord

_LEDGER = RegistrationLedger("entity records")


def register_entity_records():
    if _LEDGER.active:
        return
    try:
        _LEDGER.register_classes(RECORD_CLASSES)
        _LEDGER.add_property(
            bpy.types.Collection,
            "cp77_entity",
            bpy.props.PointerProperty(type=CP77EntityRecord),
        )
        _LEDGER.add_property(
            bpy.types.Collection,
            "cp77_appearance",
            bpy.props.PointerProperty(type=CP77AppearanceRecord),
        )
    except Exception:
        _LEDGER.cleanup()
        raise


def unregister_entity_records():
    _LEDGER.cleanup_or_raise()
