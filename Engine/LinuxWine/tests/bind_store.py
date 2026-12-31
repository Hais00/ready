#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Use the packaged, offline component builder with already verified local inputs."""
import json
from pathlib import Path
import subprocess
import sys


def main():
    app, state, runtime, client = [Path(arg).resolve(strict=True) for arg in sys.argv[1:]]
    if any(state.iterdir()):
        raise ValueError('the test requires a new private state directory')
    contents = app / 'Contents'
    support = contents / 'Resources/ReadySupport'
    service = support / 'Build/ReadySteamWineHost'
    sys.path.insert(0, str(support / 'Scripts'))
    from build_steam_wine_host import install_component

    # The installer must reject a crossed Wine pair before creating a
    # dependency directory or attempting to retrieve any input.
    probe = subprocess.run(['/usr/bin/python3', '-B', support / 'Scripts/install_steam_wine_host.py',
                            '--state-root', state, '--worker', service,
                            '--wine-config', contents / 'Resources/Engine/runtime.json',
                            '--wine-binary', contents / 'MacOS/ReadyEngine',
                            '--wine-server', contents / 'MacOS/ReadyEngine'], capture_output=True)
    if (probe.returncode != 2 or b'does not match the resident application' not in probe.stderr or
            any(state.iterdir())):
        raise ValueError('incorrect Wine pair reached the provisioning step')

    options = dict(runtime=runtime, client=client, wine_config=contents / 'Resources/Engine/runtime.json',
                   state_root=state, architecture='x86_64', out=service / 'host',
                   guardian=service / 'ready-steam-wine-guardian', wine_binary=contents / 'MacOS/ready-wine',
                   wine_server=contents / 'Resources/Engine/wine/bin/wineserver')
    first = install_component(**options)
    repeated = install_component(**options)
    if (first.get('installed') is not True or first.get('authenticated') is not False or
            repeated.get('cached') is not True or repeated.get('authenticated') is not False):
        raise ValueError('unexpected component provisioning status')
    root = Path(repeated['manifest']).resolve(strict=True).parent
    if not root.is_relative_to(state):
        raise ValueError('component escaped the private test root')
    print(json.dumps({'version': str(root)}))


if __name__ == '__main__':
    main()
