from ...core.log import debug_exception, get_logger

_LOG = get_logger(__name__)
TREE_CHANGED = "tree"
VALUE_EDITED = "value"
_HOOKS: dict[str, list] = {TREE_CHANGED: [], VALUE_EDITED: []}


def register_change_hook(kind: str, callback) -> None:
    """Call callback with each AnimGraph tree that changes, or each node property whose value is edited"""
    if callback not in _HOOKS[kind]:
        _HOOKS[kind].append(callback)


def unregister_change_hook(kind: str, callback) -> None:
    while callback in _HOOKS[kind]:
        _HOOKS[kind].remove(callback)


def notify_change(kind: str, item) -> None:
    for callback in tuple(_HOOKS[kind]):
        try:
            callback(item)
        except (ReferenceError, RuntimeError, TypeError, ValueError):
            debug_exception(_LOG, "An AnimGraph change hook failed")
