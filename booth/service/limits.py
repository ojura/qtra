"""What the party service takes from guests and from the DJ's desk, stated
once. The service enforces each bound, and publishes this table in its state
under limits.guestInput (Party.snapshot), where the stage's request desk and
the guest page read it instead of keeping bounds of their own."""

GUEST_INPUT = {
    # A chat message, from a guest or from the desk.
    'message': {'longest': 1500},
    # A song described in words, for a search by meaning.
    'description': {'shortest': 3, 'longest': 1500},
    # The name a guest or the desk signs a message or a request with.
    'name': {'longest': 60},
    # A request's dedication; the service shortens a longer one to this.
    'dedication': {'longest': 280},
    # A catalogue search: a shorter query finds nothing, and a longer one is
    # shortened to this.
    'query': {'shortest': 2, 'longest': 180},
}
