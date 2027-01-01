# Client compatibility evidence (F1–F3)

Scope: software-family compatibility on the current connection. Never infer
authentication, transport security, personal identity, or capabilities from
a name. Retain only explicit protocol identity fields; don't collect host
names, account names, addresses, environment variables or persistent IDs.

## Seed registry and provenance (2027-01-01)

| Family | Alias | Status / source |
|---|---|---|
| Mudlet | Mudlet | Original seed; [Mudlet technical manual](https://wiki.mudlet.org/w/Manual:Technical_Manual/en) confirms MTTS support; exact version coverage requires captures. [GMCP Core](https://mudstandards.org/gmcp/core/) uses Mudlet as its Hello example. |
| BeipMU | Beip, BeipMU | [Upstream GMCP.md](https://github.com/BeipDev/BeipMU/blob/master/Documentation/GMCP.md) documents the shorter Beip identity in Hello; BeipMU is the original seed alias. |
| TinTin++ | TinTin, TinTin++ | Original seed; [maintainer MTTS description](https://tintin.mudhalla.net/protocols/mtts/) confirms protocol support, not every alias/version. |
| MUSHclient | MUSHclient | Original seed; unverified wire spelling. |
| TinyFugue | TinyFugue | Original seed; unverified wire spelling. |
| PuTTY | PuTTY | Original seed; explicit claim only. [PuTTY FAQ](https://www.chiark.greenend.org.uk/~sgtatham/putty/faq.html#faq-term) explains why generic xterm is not a PuTTY identity. |
| Telnetty | Telnetty | Local implementation sends Telnetty via Core.Hello. |
| ESCapade | ESCapade | Reserved explicit alias for our own integration; no capture yet. |

No client- or version-specific capability masks or behavioral classifier
shipped. Alias presence means a matching explicit claim is recognized,
not that the client has been observed emitting that claim. Public sources
above were consulted for this initial seed; version-pinned source references
and independently captured sessions are still needed.

[MTTS](https://mudstandards.org/mud/mtts/) distinguishes software and
emulation. [Core.Hello schema](https://mudstandards.org/gmcp/core_hello/)
uses lowercase fields; the [Core package](https://mudstandards.org/gmcp/core/)
example uses capitalized fields. Support both; reject duplicate keys.

[telnetlib3](https://github.com/jquast/telnetlib3) declares ISC in its
[package metadata](https://pypi.org/project/telnetlib3/). Its public
[guide](https://telnetlib3.readthedocs.io/en/latest/guidebook.html)
documents protocol and terminal compatibility testing. No external
dataset or source code was imported. A separately published dataset's
license and consent/sanitization must be checked independently.

## Corpus and MANIAC

The existing MANIAC matrices aggregate direction and protocol/test categories,
not ground-truth client family/version labels. They are useful as a grammar
for replay variation, **not** labeled client examples. Keep real observations
and synthetic fixtures separate:
- Locally run consenting test clients against a disposable server. Record
  only allowed explicit identity messages and negotiated features; no
  application content or environment values.
- Store client build/source revision, platform, configuration, collector
  version, scenario and sanitized sequence. Mark source-derived and
  synthetic examples separately from captures.
- Replay identical sessions under multiple read sizes and scheduling orders.
  Keep legal protocol dependencies (e.g. TTYPE IS after SEND). MANIAC's
  grammar can generate variations, without interpreting generated sequences
  as measurements of client behavior.
- Use real client versions as holdouts, report coverage, precision, unknown
  abstention rate and false identifications. Never claim accuracy from
  synthetic traces.
- Candidate-specific compatibility workarounds require a reproducing trace
  and an explicit policy; never depend on classification for security.

`tests/test_fingerprint.c` exercises synthetic replay with one to 64 byte
chunks, permitted GMCP/MTTS event orders, refusal, contradictory claims,
malformed/oversized identities and 20,000 bounded random Hello inputs.
This is the first replay harness, not a collection of real client traces.

MANIAC now runs each seeded walk over identical input at chunk sizes 1, 3, 7
and unsplit. It compares parsed negotiation/SE option histograms and an
ordered test-only checksum (no application payload), in addition to the
framing oracle. `--independent` retains the previous per-chunk seed variation
for wider fuzz exploration. This verifies which semantic observations are
stable under fragmentation before comparing independently labeled clients.
The long local run (22 corpora, 16 seeds, 5000 transitions, four chunkings)
passed 1,408 walks / 7.04 million transitions. The aggregate corpus itself
does not establish client recognition accuracy.
