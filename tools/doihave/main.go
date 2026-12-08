// doihave answers one question from a terminal: is this artist or album already in my JucyAudio library?
//
// It reads the library database read-only and prints a table of the tracks whose artist, album artist, album
// title or track title hold every word typed, ignoring case and diacritics.
package main

import (
	"database/sql"
	"flag"
	"fmt"
	"io"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"slices"
	"sort"
	"strconv"
	"strings"
	"text/tabwriter"
	"unicode"
	"unicode/utf8"

	"golang.org/x/text/cases"
	"golang.org/x/text/runes"
	"golang.org/x/text/transform"
	"golang.org/x/text/unicode/norm"
	_ "modernc.org/sqlite"
)

// Exit codes, so that a script can tell a miss from a failure.
const (
	exitFound    = 0
	exitNotFound = 1
	exitUsage    = 2
	exitError    = 3
)

// The fields a search looks at, combined with |. None is all of them.
type scope int

const (
	artists    scope = 1 << iota // the artist and album artist tags
	albums                       // the album title
	titles                       // the track title
	everything = artists | albums | titles
)

// A query is what was typed: either words, each the start of a word in the fields or a glob matching a whole
// one, or with exact one pattern that a whole field has to match.
type query struct {
	words []pattern
	exact *pattern
	in    scope
}

type pattern struct {
	text  string
	glob  *regexp.Regexp // when text holds * or ?
	whole bool           // text has to be all of it, not its start
}

type track struct {
	artist, albumArtist, album string
	year, disc, number         int
	title, folder              string
}

func main() {
	dbPath := flag.String("db", "", "library database (default: $JUCYAUDIO_CONFIG/jucyaudio.db, or the platform's config folder)")
	artistTags := flag.Bool("a", false, "match the artist tags")
	albumTitles := flag.Bool("l", false, "match album titles")
	trackTitles := flag.Bool("t", false, "match track titles")
	exact := flag.Bool("x", false, "the words together have to be a whole field, not words in it")
	flag.Usage = func() {
		fmt.Fprintln(os.Stderr, "usage: doihave [-a] [-l] [-t] [-x] [-db path] words...")
		fmt.Fprintln(os.Stderr, "Without -a, -l or -t every field is matched. * and ? in a word are wildcards.")
		flag.PrintDefaults()
	}
	flag.Parse()
	var in scope
	for _, f := range []struct {
		on bool
		s  scope
	}{{*artistTags, artists}, {*albumTitles, albums}, {*trackTitles, titles}} {
		if f.on {
			in |= f.s
		}
	}
	q, ok := parseQuery(strings.Join(flag.Args(), " "), in, *exact)
	if !ok {
		flag.Usage()
		os.Exit(exitUsage)
	}

	path := *dbPath
	if path == "" {
		path = defaultDatabase()
	}
	found, err := search(path, q)
	if err != nil {
		fmt.Fprintf(os.Stderr, "doihave: %s: %v\n", path, err)
		os.Exit(exitError)
	}
	if len(found) == 0 {
		fmt.Println("no")
		os.Exit(exitNotFound)
	}
	printTable(os.Stdout, found)
}

// parseQuery splits what was typed into words as wordsOf does, keeping * and ? as wildcards. It is false when
// nothing is left to search for.
func parseQuery(typed string, in scope, exact bool) (query, bool) {
	words := strings.FieldsFunc(normalise(typed), func(r rune) bool { return !isWordRune(r) && r != '*' && r != '?' })
	if len(words) == 0 {
		return query{}, false
	}
	if in == 0 {
		in = everything
	}
	q := query{in: in}
	if exact {
		p := newPattern(strings.Join(words, " "), true)
		q.exact = &p
		return q, true
	}
	for _, w := range words {
		q.words = append(q.words, newPattern(w, false))
	}
	return q, true
}

func newPattern(text string, whole bool) pattern {
	p := pattern{text: text, whole: whole}
	if strings.ContainsAny(text, "*?") {
		expr := strings.NewReplacer(`\*`, `.*`, `\?`, `.`).Replace(regexp.QuoteMeta(text))
		p.glob = regexp.MustCompile("^" + expr + "$")
	}
	return p
}

func (p pattern) matches(s string) bool {
	switch {
	case p.glob != nil:
		return p.glob.MatchString(s)
	case p.whole:
		return s == p.text
	default:
		return strings.HasPrefix(s, p.text)
	}
}

// search returns the tracks the query matches, sorted by album, folder, disc and track. The library is read
// whole: the app's full-text index would be faster, but it does not cover the album artist, and has no
// wildcard inside a word, so it would find less.
func search(path string, q query) ([]track, error) {
	if _, err := os.Stat(path); err != nil {
		return nil, err
	}
	// A URI filename, escaped so that a '#' or '?' in the path stays part of it; mode=ro opens no write
	// handle at all, and query_only refuses any statement that would write.
	dsn := "file:" + (&url.URL{Path: filepath.ToSlash(path)}).EscapedPath() + "?mode=ro&_pragma=query_only(1)"
	db, err := sql.Open("sqlite", dsn)
	if err != nil {
		return nil, err
	}
	defer db.Close()

	// One read transaction, so that the tracks and their folders come from one snapshot even while
	// JucyAudio writes to the library.
	tx, err := db.Begin()
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()

	rows, err := tx.Query(`SELECT COALESCE(artist_name, ''), COALESCE(album_artist_name, ''), COALESCE(album_title, ''),
	                              COALESCE(year, 0), COALESCE(disc_number, 0), COALESCE(track_number, 0),
	                              COALESCE(NULLIF(title, ''), filename), folder_id
	                       FROM Tracks`)
	if err != nil {
		return nil, err
	}
	var found []track
	var folderIDs []int64
	for rows.Next() {
		var t track
		var folderID int64
		if err := rows.Scan(&t.artist, &t.albumArtist, &t.album, &t.year, &t.disc, &t.number, &t.title, &folderID); err != nil {
			rows.Close()
			return nil, err
		}
		if t.matches(q) {
			found = append(found, t)
			folderIDs = append(folderIDs, folderID)
		}
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		return nil, err
	}

	folders, err := folderPaths(tx)
	if err != nil {
		return nil, err
	}
	for i := range found {
		found[i].folder = folders[folderIDs[i]]
	}
	sort.SliceStable(found, func(i, j int) bool { return found[i].less(found[j]) })
	return found, nil
}

// matches says whether every word of the query matches a word of the fields in scope, taken together, or with
// -x whether one of those fields, its words joined by single spaces, matches the pattern.
func (t track) matches(q query) bool {
	var fields []string
	if q.in&artists != 0 {
		fields = append(fields, t.artist, t.albumArtist)
	}
	if q.in&albums != 0 {
		fields = append(fields, t.album)
	}
	if q.in&titles != 0 {
		// Compilations often carry the band only here, as "Band - Song" under the label's name.
		fields = append(fields, t.title)
	}
	if q.exact != nil {
		for _, f := range fields {
			if q.exact.matches(strings.Join(wordsOf(f), " ")) {
				return true
			}
		}
		return false
	}
	text := wordsOf(strings.Join(fields, " "))
	for _, w := range q.words {
		if !slices.ContainsFunc(text, w.matches) {
			return false
		}
	}
	return true
}

type folder struct {
	parent     int64
	name, path string
}

// folderPaths maps every folder to its path as the app shows it: actual_path keeps the case it has on disk,
// root_path is the same path normalised for lookups, and a library from before schema version 15 has only
// that. A folder an old version stored without either gets its parent's path and its own name.
func folderPaths(tx *sql.Tx) (map[int64]string, error) {
	rows, err := tx.Query(`SELECT folder_id, COALESCE(parent_id, 0), name, COALESCE(NULLIF(actual_path, ''), root_path, '') FROM Folders`)
	if err != nil {
		rows, err = tx.Query(`SELECT folder_id, COALESCE(parent_id, 0), name, COALESCE(root_path, '') FROM Folders`)
	}
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	folders := map[int64]folder{}
	for rows.Next() {
		var id int64
		var f folder
		if err := rows.Scan(&id, &f.parent, &f.name, &f.path); err != nil {
			return nil, err
		}
		folders[id] = f
	}
	if err := rows.Err(); err != nil {
		return nil, err
	}
	paths := make(map[int64]string, len(folders))
	for id := range folders {
		paths[id] = pathOf(folders, id)
	}
	return paths, nil
}

func pathOf(folders map[int64]folder, id int64) string {
	var names []string
	for seen := 0; seen < 1000; seen++ { // a cycle in a damaged table ends here, not in a hang
		f, ok := folders[id]
		if !ok {
			break
		}
		if f.path != "" && len(names) == 0 {
			return f.path // as stored, separators and all
		}
		if f.path != "" {
			return filepath.Join(append([]string{f.path}, names...)...)
		}
		names = append([]string{f.name}, names...)
		id = f.parent
	}
	return filepath.Join(names...)
}

// less orders by album as the reader sees it, so that copies of one album in several folders, whatever the
// case or accents of their tags, are listed together; then by folder, and within a folder by disc and track.
func (t track) less(o track) bool {
	if a, b := normalise(t.heading()), normalise(o.heading()); a != b {
		return a < b
	}
	if t.folder != o.folder {
		return t.folder < o.folder
	}
	if t.disc != o.disc {
		return t.disc < o.disc
	}
	if t.number != o.number {
		return t.number < o.number
	}
	return t.title < o.title
}

func (t track) heading() string {
	artist := t.albumArtist
	if artist == "" {
		artist = t.artist
	}
	album := t.album
	if album == "" {
		album = "(no album)"
	}
	if t.year > 0 {
		return fmt.Sprintf("%s - %s (%d)", artist, album, t.year)
	}
	return fmt.Sprintf("%s - %s", artist, album)
}

// printTable prints one row per track. Long values are cut short, so that the columns stay readable; the
// folder is last and never cut, so that it can be copied.
func printTable(out io.Writer, found []track) {
	w := tabwriter.NewWriter(out, 0, 0, 2, ' ', 0)
	fmt.Fprintln(w, "Artist\tAlbum\tYear\t#\tTitle\tFolder")
	fmt.Fprintln(w, "------\t-----\t----\t-\t-----\t------")
	for _, t := range found {
		fmt.Fprintf(w, "%s\t%s\t%s\t%s\t%s\t%s\n",
			cut(t.artist, 30), cut(t.album, 40), blankIfZero(t.year), blankIfZero(t.number), cut(t.title, 50), cell(t.folder))
	}
	w.Flush()
}

func cut(s string, most int) string {
	s = cell(s)
	if r := []rune(s); len(r) > most {
		return string(r[:most-1]) + "…"
	}
	return s
}

// cell makes a value one table cell: a tab or line break in it would start a new column or row. A control
// character is shown as its Unicode control picture, a tab as "␉" and a line feed as "␊", so that a
// folder named with one is not shown as the name of another; a backslash escape would be ambiguous in a
// Windows path. The rare C1 controls are shown by code point.
func cell(s string) string {
	var b strings.Builder
	for _, r := range s {
		switch {
		case r < 0x20:
			b.WriteRune(0x2400 + r)
		case r == 0x7f:
			b.WriteRune(0x2421)
		case unicode.IsControl(r):
			fmt.Fprintf(&b, "<U+%04X>", r)
		default:
			b.WriteRune(r)
		}
	}
	return b.String()
}

func blankIfZero(n int) string {
	if n == 0 {
		return ""
	}
	return strconv.Itoa(n)
}

// defaultDatabase is where JucyAudio keeps its library unless its config says otherwise.
func defaultDatabase() string {
	if dir := os.Getenv("JUCYAUDIO_CONFIG"); dir != "" {
		return filepath.Join(dir, "jucyaudio.db")
	}
	if runtime.GOOS == "windows" {
		return filepath.Join(os.Getenv("LOCALAPPDATA"), "jucyaudio", "jucyaudio.db")
	}
	home, _ := os.UserHomeDir()
	return filepath.Join(home, "Library", "Application Support", "jucyaudio", "jucyaudio.db")
}

// Case folding, not lower-casing: it also makes the final sigma "ς" the "σ" that "Σ" lowers to.
var stripMarks = transform.Chain(norm.NFD, runes.Remove(runes.In(unicode.Mn)), cases.Fold(), norm.NFC)

// normalise folds case and drops diacritics, so that "bjork" finds "Björk" and "BJÖRK". ASCII text, most of a
// library, skips the Unicode transform: it is what makes reading a million tracks take one second, not five.
func normalise(s string) string {
	ascii := true
	for i := 0; i < len(s); i++ {
		if s[i] >= utf8.RuneSelf {
			ascii = false
			break
		}
	}
	if !ascii {
		if out, _, err := transform.String(stripMarks, s); err == nil {
			s = out
		}
	}
	return strings.ToLower(s)
}

// wordsOf splits normalised text into its words, at anything that is not a letter or a digit: "AC/DC" is
// "ac" and "dc", "Mountain Of Misery - High" is four words.
func wordsOf(s string) []string {
	return strings.FieldsFunc(normalise(s), func(r rune) bool { return !isWordRune(r) })
}

func isWordRune(r rune) bool { return unicode.IsLetter(r) || unicode.IsDigit(r) }
