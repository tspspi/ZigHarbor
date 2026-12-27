# FreeBSD overlay port

This port uses the main repository as its distfile. After pushing a buildable
revision, set `GH_ACCOUNT` to the GitHub owner and `GH_PROJECT` to the actual
repository name. Set `GH_TAGNAME` to the published immutable tag or commit.
If the release is not `v0.1.0`, also update `DISTVERSION` and
`DISTVERSIONPREFIX` in the port.

Generate `distinfo` with the FreeBSD ports `make makesum` target and verify
`fetch`, `checksum`, `build`, and `stage` against that same source.
The project build runs with GNU Make through `USES=gmake`. Its binaries,
sample configuration, dashboard and bundled cJSON license are staged by
the root `Makefile`. No repository URL or distfile checksum is assumed.
