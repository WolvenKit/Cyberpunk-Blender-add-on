from ..gltf.garment_support import is_garment_support_morph


def has_shape_keys(obj):
    data = getattr(obj, "data", None)
    shape_keys = getattr(data, "shape_keys", None)
    return bool(shape_keys and shape_keys.key_blocks)


def shape_key_by_name(obj, name):
    if not has_shape_keys(obj):
        return None
    return obj.data.shape_keys.key_blocks.get(name)


def has_garment_support(obj) -> bool:
    """Whether the mesh object has a GarmentSupport shape key"""
    return has_shape_keys(obj) and any(
        is_garment_support_morph(block.name) for block in obj.data.shape_keys.key_blocks
    )
