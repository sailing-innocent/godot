"""HatFactory LuisaCompute Vulkan 1.4 renderer module configuration."""

import os


def can_build(env, platform):
    enabled = bool(env.get("hf_luisa_renderer", False)) or os.environ.get("HF_LUISA_ENABLED") == "1"
    if not enabled:
        return False
    if platform not in ("windows", "linuxbsd"):
        return False
    # Single-VkDevice sharing requires Godot's Vulkan + Volk driver.
    return bool(env.get("vulkan", False) and env.get("use_volk", False))


def configure(env):
    pass


def get_doc_classes():
    return ["HFLuisaRenderer"]


def get_doc_path():
    return "doc_classes"
