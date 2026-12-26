# account — capability docs

The identity and account workflows: what the app does with people's data (keys, cards, contacts, devices, the locker
format stay people's) when it needs net and delivery. Our own account (`OwnAccount`): our card — its relay list,
re-issuing and announcing it, getting it back from our relays' directories, the card our registrations carry (its data
and rules stay people's `OwnCards`) — our devices (the list, names, taking one off, the main role, a new list), linking
a device, the account locker's lifecycle and publish and a restore from the recovery phrase, and our profile (the Me
page's view, the nickname, our photo, our locator), over Ports its holder fills (the stores, the orchestrator's own card
and sends, what the locker keeps of groups, cards and grants, the lifecycle). It holds the account locker — seal,
publish, fetch, restore, the exported copy (`AccountLockerWorkflow`) — and our profile icon's sync
(`OwnProfileIconSync`). Other people (`KnownPeople`, the second feature object; neither reaches the other, what one
needs of the other goes through their holder's ports): our contacts and the peers whose cards we hold, kept fresh — a
contact's nickname and photo from the directory when stale, one at a time or in a sweep spaced out, the contact page's
Refresh and its relay line, their photos (one fetch at a time per photo, a failed one waits before the next try), the
directory's lookup cards kept once they verify, the nickname a kept card carries, and where an account's stored card is
asked (our relays, then the other http directories) — over Ports its holder fills (the address book, the identity and
the kept cards, the settings' directories, the orchestrator's card fetch and contact routes, the pages' redraw, the
lifecycle). Its workflows: contact refresh (`ContactRefreshWorkflow`), card exchange (`ContactCardExchange`), contacts'
profiles from the directory (`ContactProfileRefresh`); the directory search (`PeopleSearch`, over the
`PeopleSearchSources` port `KnownPeople` fills), and the account-card locator — the QR code and invite link
(`ContactLocator`).
The account's registrations with providers (`ProviderRegistrations`: one per provider, shared by its services; where a
provider answers no signed receipt yet, the relay is the registrar): the preferred relay's registration
(register, renew on a preferred change, the self-heal of one lost with its backoff) and our account on our other relays
(`RelayRegistrationsWorkflow`). Delivery's `RelayAccess`, relays only, asks it through `AccountRegistrations` (our
registered Account ID, whether a relay of ours holds our registration, a relay saying it does not, a relay leaving or
staying). A receipt a registration answers is kept only when it names the provider whose registrar that relay is
(`RelayAccess::ProviderOf`): a node relay's owner, as it was added; for an https relay, the owner its certificate names
when that owner's kept card lists the relay as theirs. With no such owner known, none is kept.
A capability of its own, below messaging.

**Paths** (`modules/account/`, included as `"account/…"`, namespace `pp::account`; cpp-source-layout CS006): [`account/`](../) — the account-card locator; [`hub/`](../hub/) — the account and contact workflows, OwnAccount, KnownPeople and ProviderRegistrations.
Its targets are in [`CMakeLists.txt`](../CMakeLists.txt) (`pp_account`, `pp_account_hub`); its tests carry the CTest label `capability:account`.

**Not here (yet):** the app's profile session owns
`ProviderRegistrations`, `OwnAccount` and `KnownPeople` (in messaging's `SessionRuntimes`) and the people's data objects
they read (the address book, the kept cards and their rows, the key resolver, the directory's cached hits); the
conversations hub borrows them, fills their ports and opens and closes them with each profile. A stranger's price read from its kept card stays pricing's (the
hub's card readers), as does what the directory's hits say of it. What the locker keeps of groups and relay grants, and a restore's groups and
grants once messaging is up, stay messaging's (through `OwnAccount`'s ports). The renewal of the org's AI service token
is the app's (its session's), on our relays' registrations until the provider's receipt replaces
them. The account card service stays delivery's; contact actions, sharing a contact into a chat and peer labels stay
messaging's.

**Below it:** delivery, content, net, payment, people and the base; card exchange uses delivery's contact-card payloads
(`common/chat`). Messaging builds on it; calls and broadcast do not use it.

This folder holds the capability's own docs: documentation lives with what it describes.
