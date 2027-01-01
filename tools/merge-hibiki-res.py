#!/usr/bin/env python3
"""Overlay-merge Hibiki resource JSON files without modifying upstream default_*.json."""

import argparse
import json
from typing import Any


def merge_dict(base: dict[str, Any], over: dict[str, Any]) -> None:
    for key, val in over.items():
        if isinstance(val, dict):
            existing = base.get(key)
            if isinstance(existing, dict):
                merge_dict(existing, val)
            else:
                base[key] = json.loads(json.dumps(val))
        else:
            base[key] = val


def _item_key(item: Any) -> str | None:
    if isinstance(item, str):
        return item if item else None
    if isinstance(item, dict):
        if "command" in item:
            return f"cmd:{item['command']}"
        if "submenu" in item:
            return f"sub:{item['submenu']}"
    return None


def _matches_anchor(item: Any, anchor: str) -> bool:
    if isinstance(item, str):
        return item == anchor
    if isinstance(item, dict):
        return item.get("command") == anchor or item.get("submenu") == anchor
    return False


def _merge_list_ops(target_list: list[Any], op: dict[str, Any]) -> None:
    existing_keys = {k for k in (_item_key(x) for x in target_list) if k is not None}

    def filter_new(items: list[Any]) -> list[Any]:
        out = []
        for it in items:
            k = _item_key(it)
            if k is not None and k in existing_keys:
                continue
            if k is not None:
                existing_keys.add(k)
            out.append(it)
        return out

    if "insert_after" in op:
        anchor = op["insert_after"]
        items = filter_new(op.get("items", []))
        if items:
            idx = next((i for i, x in enumerate(target_list) if _matches_anchor(x, anchor)), None)
            if idx is None:
                target_list.extend(items)
            else:
                target_list[idx + 1 : idx + 1] = items

    if "insert_before" in op:
        anchor = op["insert_before"]
        items = filter_new(op.get("items_before", op.get("items", [])))
        if items:
            idx = next((i for i, x in enumerate(target_list) if _matches_anchor(x, anchor)), None)
            if idx is None:
                target_list.extend(items)
            else:
                target_list[idx:idx] = items

    if "append" in op:
        items = filter_new(op["append"])
        if items:
            target_list.extend(items)


def merge_layout(base: dict[str, Any], over: dict[str, Any]) -> None:
    for key, val in over.items():
        if isinstance(val, list):
            base[key] = val
        elif isinstance(val, dict):
            target = base.get(key)
            if isinstance(target, list):
                _merge_list_ops(target, val)
            elif isinstance(target, dict):
                merge_dict(target, val)
            else:
                base[key] = val
        else:
            base[key] = val


def main() -> None:
    parser = argparse.ArgumentParser(description="Overlay-merge Hibiki JSON resources.")
    parser.add_argument("mode", choices=["dict", "layout"])
    parser.add_argument("base")
    parser.add_argument("overlay")
    parser.add_argument("out")
    parser.add_argument("--pretty", action="store_true")
    args = parser.parse_args()

    with open(args.base, encoding="utf-8") as bf:
        base = json.load(bf)
    with open(args.overlay, encoding="utf-8") as of:
        overlay = json.load(of)

    if args.mode == "dict":
        merge_dict(base, overlay)
    else:
        merge_layout(base, overlay)

    with open(args.out, "w", encoding="utf-8") as outf:
        json.dump(base, outf, ensure_ascii=False, indent=4 if args.pretty else None)


if __name__ == "__main__":
    main()
