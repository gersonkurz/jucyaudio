# doihave

Do I already have this artist or album? Asks the JucyAudio library from a terminal.

```
doihave björk                  # artist, album artist, album or track title hold every word
doihave -a the the             # the artist tags only
doihave -l dark side           # album titles only
doihave -t mountain of misery  # track titles only
doihave -a -l cor de lux       # artist tags and album titles
doihave -l "best of*"          # * and ? are wildcards within a word
doihave -x -a cor de lux       # the artist is "Cor de Lux", not "Cor de Lux & Friends"
```

The output is a table with one row per track: artist, album, year, track number, title and the folder as it
is on disk. Rows are sorted by album, so that copies of one album in several folders are listed together.
A control character in a value is shown as its Unicode control picture, a tab as `␉` and a line break as
`␊`, so that it does not break the table and a tab in a folder name is not shown as a space. A name that
itself contains such a picture character would look the same; no music library is expected to hold one.

Without `-a`, `-l` or `-t` all fields are searched; with any of them only those named. Track titles count by
default because compilations often name the band only there, as "Band - Song" under the label's name as
artist. Case and diacritics are ignored, and punctuation separates words: `ac/dc` is the words `ac` and `dc`.

Every word typed has to be the start of a word in those fields: `bjo` finds `Björk`, `lux` does not find
`Deluxe`. A word with `*` (any run of characters) or `?` (one character) has to match a whole word instead:
`*luxe` and `*lux*` find `Deluxe`, `*lux` does not. Quote wildcards in a Unix shell so it does not expand them.

With `-x` the words typed, taken together, have to be one whole field (an artist, album artist, album or
title) word for word; wildcards there can span words, so `-x -l best of*` finds every album titled "Best
Of ...".

Exit codes: 0 found, 1 not found, 2 usage error, 3 the database could not be read.

The whole library is read for every search, about two seconds for 1.5 million tracks. The app's full-text
index would be faster, but it does not cover the album artist, so it would find less.

The database is `$JUCYAUDIO_CONFIG/jucyaudio.db`, or the platform default
(`%LOCALAPPDATA%\jucyaudio\jucyaudio.db`, `~/Library/Application Support/jucyaudio/jucyaudio.db`);
`-db path` names another. A `[Database] Filename` set in the app's config is not read: pass it with `-db`.

It opens the database read-only and never writes to it, so it can run while JucyAudio is open. Like
any reader of a database in WAL mode, it may leave the `-wal` and `-shm` files next to it, which
SQLite manages.

## Build

```
go build                                   # for this machine
GOOS=windows GOARCH=arm64 go build         # or any other target; no C compiler needed
GOOS=darwin  GOARCH=arm64 go build
go test
```
