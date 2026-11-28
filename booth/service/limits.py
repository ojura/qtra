"""GUEST_INPUT holds the bounds on the text accepted by the party service from
guests and from the DJ's desk, and it is the single source of truth for them.
The service enforces each bound and publishes the table in its state under
limits.guestInput (Party.snapshot). The stage's request desk and the guest
page read the bounds there and do not keep bounds of their own."""

GUEST_INPUT = {
    # A chat message, from a guest or from the desk.
    'message': {'longest': 1500},
    # A song described in words, for a search by meaning.
    'description': {'shortest': 3, 'longest': 1500},
    # The name under which a guest or the desk sends a message or a request.
    'name': {'longest': 60},
    # A request's dedication; the service shortens a longer one to this length.
    'dedication': {'longest': 280},
    # A catalogue search: the service returns an empty result for a shorter
    # query and shortens a longer one to this length.
    'query': {'shortest': 2, 'longest': 180},
}
