"""Audit the single approved model request in the installed Files upgrade."""

import contextlib
import hashlib
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile


APPROVED = "# Files Panel Proof\n\n🧪 PaneCode74021963 is the numeric Files panel verification code.\n"
PRIVATE = ("FILES_FILTER_PRIVATE", "FILES_OTHER_ROOT_PRIVATE", "FILES_PANE_HISTORY_BEFORE_UPGRADE")


def audit_packet(packet, trial):
    messages = packet.get("messages", [])
    text = json.dumps(messages, ensure_ascii=False)
    if not (trial / "send-approved").exists() or any(marker in text for marker in PRIVATE) or packet.get("tools"):
        return None
    user = [message.get("content", "") for message in messages if message.get("role") == "user"]
    return "approved" if len(user) == 1 and user[0].endswith("[north/approved.md]\n" + APPROVED) else None


def state(trial, expected_runs):
    uri = (trial / "history/history.sqlite3").as_uri() + "?mode=ro"
    with contextlib.closing(sqlite3.connect(uri, uri=True)) as db:
        workspaces = db.execute("SELECT id,name,root_path,root_identity FROM workspaces").fetchall()
        if len(workspaces) != 1 or workspaces[0][1] != "Files pane regression" or not all(workspaces[0]):
            raise AssertionError("the named workspace or verified root did not survive installation")
        for table in ("conversations", "tasks", "runs"):
            if db.execute(f"SELECT count(*) FROM {table}").fetchone()[0] != expected_runs:
                raise AssertionError(f"local browsing or retirement changed the expected {table} count")
        runs = db.execute("SELECT id,conversation,status,text FROM runs ORDER BY rowid").fetchall()
        owners = db.execute("SELECT DISTINCT workspace FROM conversations").fetchall()
        if owners != [(workspaces[0][0],)] or any(run[2] != "completed" for run in runs):
            raise AssertionError("an installed phase lost a workspace membership or completed run")
        materials = db.execute("SELECT name,content,sha256,allow_send,approved_endpoint FROM materials").fetchall()
        return workspaces, runs, materials


def main(argv):
    fixtures, exe, runtime, llm, previous, current, evidence = argv
    sys.path.insert(0, fixtures)
    from local_wire_audit import audit_model_calls

    output = Path(evidence)
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="loom-files-pane-") as location:
        trial = Path(location)
        staged_runtime = trial / "runtime"
        if not (Path(runtime) / "workbench.exe").is_file():
            raise AssertionError("the runtime directory does not contain the Loom release")
        shutil.copytree(runtime, staged_runtime)
        probe = staged_runtime / Path(exe).name
        shutil.copy2(exe, probe)
        for name in ("north", "south"):
            (trial / "records" / name).mkdir(parents=True)
        records = trial / "records"
        (records / "north/approved.md").write_bytes(APPROVED.encode("utf-8"))
        (records / "north/filtered.txt").write_text("PaneCode1234 " + PRIVATE[0], encoding="utf-8")
        (records / "south/other.md").write_text("PaneCode1234 " + PRIVATE[1], encoding="utf-8")

        with audit_model_calls(lambda packet: audit_packet(packet, trial)) as (endpoint, events):
            env = dict(os.environ, LOOM_AI_VLLM_ENDPOINT=endpoint)
            command = [str(probe), str(staged_runtime), llm, previous, current, str(trial), evidence]
            subprocess.run([*command, "seed"], env=env, cwd=staged_runtime, timeout=40, check=True)
            workspace, seed_runs, old_materials = state(trial, 1)
            if old_materials or events or PRIVATE[2] not in seed_runs[0][3]:
                raise AssertionError("seeding the legacy workspace exposed a private file")
            subprocess.run([*command, "upgrade"], env=env, cwd=staged_runtime, timeout=100, check=True)
            new_state = state(trial, 2)
            payload = APPROVED.encode("utf-8")
            expected = [("north/approved.md", payload, hashlib.sha256(payload).hexdigest().encode("ascii"), 1, endpoint)]
            current_workspace, runs, materials = new_state
            if (current_workspace != workspace or runs[:1] != seed_runs or "74021963" not in runs[1][3]
                    or materials != expected or events != ["approved"]):
                raise AssertionError("upgrade or local preview changed the workspace or exceeded the approved model scope")
            subprocess.run([*command, "rollback"], env=env, cwd=staged_runtime, timeout=40, check=True)
            if state(trial, 2) != new_state or events != ["approved"]:
                raise AssertionError("rollback did not preserve both runs and the original material scope")
    print("Files 0.6 owned the visible browser DLL, retired its widget on stop and uninstall, and restored Files 0.5 without changing chat history.")


if __name__ == "__main__":
    main(sys.argv[1:])
