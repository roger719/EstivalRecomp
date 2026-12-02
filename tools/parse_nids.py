#!/usr/bin/env python3
import os
import json
import yaml

def parse_nids():
    db_dir = "tools/vita-headers/db/360"
    nids_map = {}

    for root, dirs, files in os.walk(db_dir):
        for file in files:
            if file.endswith(".yml"):
                yaml_path = os.path.join(root, file)
                with open(yaml_path, "r", encoding="utf-8") as f:
                    try:
                        data = yaml.safe_load(f)
                    except Exception as e:
                        continue
                    if not data or "modules" not in data:
                        continue

                    for mod_name, mod_data in data["modules"].items():
                        if "libraries" not in mod_data:
                            continue
                        for lib_name, lib_data in mod_data["libraries"].items():
                            funcs = lib_data.get("functions", {})
                            if funcs:
                                for func_name, nid in funcs.items():
                                    nid_hex = f"0x{nid:08X}"
                                    nids_map[nid_hex] = {
                                        "name": func_name,
                                        "module": mod_name,
                                        "library": lib_name
                                    }
                            vars_map = lib_data.get("variables", {})
                            if vars_map:
                                for var_name, nid in vars_map.items():
                                    nid_hex = f"0x{nid:08X}"
                                    nids_map[nid_hex] = {
                                        "name": var_name,
                                        "module": mod_name,
                                        "library": lib_name,
                                        "is_variable": True
                                    }

    out_path = "game_data/nids_db.json"
    os.makedirs("game_data", exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(nids_map, f, indent=2)

    print(f"[+] Traitement termine: {len(nids_map)} NIDs PS Vita enregistres dans {out_path}.")

if __name__ == "__main__":
    parse_nids()
