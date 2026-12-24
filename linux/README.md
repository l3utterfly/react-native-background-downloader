# Background downloads on Linux

Layla registers `RNBackgroundDownloader` and streams HTTP(S) responses through the host's
libcurl client. Transfers run in the app process. Closing Layla interrupts them. The first
task listing on relaunch restarts interrupted downloads after JavaScript has registered their
task objects. A manual pause persists until the caller resumes it.

Each task has a private journal in `LocalState/background-downloads`. An exclusive lock gives
one process ownership of the profile. Partial files live in `.layla-downloads` beside the
destination. On resume, the client requests the remaining bytes using the saved ETag or
Last-Modified date. It verifies the response range and restarts from byte zero when the
server returns a full response or the saved partial lacks a validator.

A connection that breaks off, delivers nothing for a minute or ends in HTTP 408, 429 or 5xx is
tried again every five seconds from where it stopped. After 120 tries in a row without a new
byte the download fails. Its journal and partial file stay for three days, so starting the same
download again continues it. A full disk or an HTTP error like 404 fails at once and removes both.

After the transfer finishes, the module flushes the partial file, records its size, then
renames it into place. It retains a completion receipt until the consumer calls
`completeHandler(id)`. This lets the app finish a ZIP install across a restart. Stopping an
active task removes its journal and partial file.

From the Layla checkout, bundle `downloader-test` and run `bash linux/scripts/test.sh downloader`.
The three launches share a temporary profile and a loopback HTTP fixture. The separate
`localdream` test installs the real runtime pack and generates an image on CPU.
