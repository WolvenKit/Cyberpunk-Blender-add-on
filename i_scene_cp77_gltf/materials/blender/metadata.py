# The multilayer fields a game material has only when its template uses them.
_MULTILAYER_KEYS = ("GlobalNormal", "MultilayerMask")


def material_metadata(material_data):
    if "BaseMaterial" not in material_data:
        return None
    data = material_data.get("Data", {})
    return {
        "Name": material_data.get("Name", ""),
        "BaseMaterial": material_data["BaseMaterial"],
        **{key: data[key] for key in _MULTILAYER_KEYS if data.get(key) is not None},
    }


def apply_material_metadata(material, metadata):
    """Preserve source metadata without retagging unchanged shared materials"""
    values = {
        "cp77_source_material_name": metadata["Name"],
        "BaseMaterial": metadata["BaseMaterial"],
        **{key: metadata[key] for key in _MULTILAYER_KEYS if key in metadata},
    }
    for key in _MULTILAYER_KEYS:
        if key not in values and key in material:
            del material[key]
    for key, value in values.items():
        if key not in material or material.get(key) != value:
            material[key] = value
