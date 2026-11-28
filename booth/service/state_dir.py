"""This module gives the paths of the booth's state folder and of the admin
token file in it. The folder holds the service's database, its published
state, the admin token, the stage host's record and the helpers' logs and
sockets. Every booth tool accepts another folder with --data and uses
DEFAULT_DATA when --data is not given."""
from pathlib import Path

DEFAULT_DATA = Path.home() / '.local/state/larics-dj'

# The service writes its admin token into this file in its state folder, and
# every admin client reads the token from the file: djctl, the launcher, the
# desk helper and the stage. The stage finds the file through the path in the
# adminTokenFile field of the state file written by the service.
ADMIN_TOKEN = 'admin-token'


def admin_token_file(data):
    return Path(data) / ADMIN_TOKEN
