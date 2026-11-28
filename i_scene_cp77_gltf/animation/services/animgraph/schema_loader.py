import os

from ....assetio.documents import load_json_payload
from ....assetio.resources import get_animgraph_dir
from ....core.log import debug_exception, get_logger
from ...model.animgraph.schema import registry, serialized_fields

_LOG = get_logger(__name__)


def _bundled(name, empty):
    path = os.path.join(get_animgraph_dir(), name)
    if not os.path.exists(path):
        return empty
    try:
        return load_json_payload(path)
    except Exception:
        debug_exception(_LOG, "AnimGraph schema load details for %s", name)
        return empty


def load_animgraph_schema():
    fields = _bundled("wolvenkit_fields.json", {})
    serialized_fields.install(
        fields.get("classes", {}) if isinstance(fields, dict) else {}
    )
    registry.install_records(_bundled("newanimnodes.json", []))


def clear_animgraph_schema():
    serialized_fields.install({})
    registry.install_records(())
