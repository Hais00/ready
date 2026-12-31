# SPDX-License-Identifier: GPL-3.0-only
"""Build the pinned ReadyXbox when needed and embed it with the settings of its Microsoft client."""
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import sys

from stage_ready_epic import install_framework

ROOT = Path(__file__).resolve().parents[1]
RECIPE = ROOT / "Engine/ReadyXbox/build.py"
CLIENT = {"ReadyXboxClientID": "READY_XBOX_CLIENT_ID", "ReadyXboxRedirectURI": "READY_XBOX_REDIRECT_URI"}


def recipe():
    specification = importlib.util.spec_from_file_location("ready_xbox_build", RECIPE)
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)
    return module


def prepare_ready_xbox():
    """Before the launcher is compiled: Package.swift links the framework that it finds."""
    if not recipe().is_current():
        subprocess.run([sys.executable, RECIPE], check=True)


def install_ready_xbox(app):
    install_framework(app, "ReadyXbox", recipe().OUTPUT)


def client_settings(environment=os.environ):
    """Info.plist entries for the client ID of whoever builds Ready. The ID is public, there is no secret."""
    settings = {key: environment[variable].strip() for key, variable in CLIENT.items() if environment.get(variable)}
    client = settings.get("ReadyXboxClientID")
    if client and not re.fullmatch(r"[0-9A-Fa-f]{8}(-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}", client):
        raise ValueError("READY_XBOX_CLIENT_ID must be the application (client) ID of a Microsoft registration")
    redirect = settings.get("ReadyXboxRedirectURI")
    if redirect and not re.fullmatch(r"[a-z][a-z0-9.+-]*://[!-~]+", redirect):
        raise ValueError("READY_XBOX_REDIRECT_URI must be the redirect registered for the client")
    return settings
