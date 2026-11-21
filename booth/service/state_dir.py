"""The booth's state folder: the service's database, its published state,
the admin token, the stage host's record and the helpers' logs and sockets.
Every booth tool takes another with --data; this is where they look when it
is not given."""
from pathlib import Path

DEFAULT_DATA = Path.home() / '.local/state/larics-dj'

# The service writes its admin token into this file of its state folder, and
# every admin client reads it there: djctl, the launcher, the desk helper, and
# the stage, which takes the file's path from the state file the service
# writes (adminTokenFile).
ADMIN_TOKEN = 'admin-token'


def admin_token_file(data):
    return Path(data) / ADMIN_TOKEN
