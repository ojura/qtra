"""The booth's state folder: the service's database, its published state,
the admin token, the stage host's record and the helpers' logs and sockets.
Every booth tool takes another with --data; this is where they look when it
is not given."""
from pathlib import Path

DEFAULT_DATA = Path.home() / '.local/state/larics-dj'
