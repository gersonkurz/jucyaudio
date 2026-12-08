package main

import (
	"bytes"
	"database/sql"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
	"testing"
)

func TestNormalise(t *testing.T) {
	for in, want := range map[string]string{"Björk": "bjork", "BJÖRK": "bjork", "Sigur Rós": "sigur ros", "AC/DC": "ac/dc", "Mộ": "mo", "ΟΣ": "οσ", "ος": "οσ"} {
		if got := normalise(in); got != want {
			t.Errorf("normalise(%q) = %q, want %q", in, got, want)
		}
	}
}

func TestTableHasOneRowOfSixColumnsPerTrack(t *testing.T) {
	var out bytes.Buffer
	printTable(&out, []track{{artist: "A\tB", album: "Intro\nLive", title: "x\ry\u0085", folder: "/m/a\tb", year: 2001, number: 1}})
	lines := strings.Split(strings.TrimRight(out.String(), "\n"), "\n")
	if len(lines) != 3 {
		t.Fatalf("table = %q, want a header, a rule and one row", out.String())
	}
	// Columns are padded with at least two spaces. A value's own control characters are shown, not obeyed,
	// and not as a space: the folder "/m/a<tab>b" must not be printed as the folder "/m/a b".
	want := []string{"A␉B", "Intro␊Live", "2001", "1", "x␍y<U+0085>", "/m/a␉b"}
	if got := regexp.MustCompile(` {2,}`).Split(lines[2], -1); !slices.Equal(got, want) {
		t.Errorf("row = %q, want the cells %q", got, want)
	}
}

func TestCutKeepsShortValuesAndMarksLongOnes(t *testing.T) {
	if got := cut("Björk", 30); got != "Björk" {
		t.Errorf("cut short = %q", got)
	}
	if got := cut("Sigur Rós Ágætis byrjun", 10); got != "Sigur Rós…" {
		t.Errorf("cut long = %q", got)
	}
}

// fixture writes a library with the columns doihave reads, as the app's schema has them. withActualPath false
// is a library from before schema version 15.
func fixture(t *testing.T, withActualPath bool) string {
	t.Helper()
	path := filepath.Join(t.TempDir(), "jucyaudio.db")
	db, err := sql.Open("sqlite", path)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	folders := `CREATE TABLE Folders (folder_id INTEGER PRIMARY KEY, parent_id INTEGER, name TEXT NOT NULL, root_path TEXT, actual_path TEXT)`
	insertFolder := `INSERT INTO Folders VALUES (?, ?, ?, ?, ?)`
	if !withActualPath {
		folders = `CREATE TABLE Folders (folder_id INTEGER PRIMARY KEY, parent_id INTEGER, name TEXT NOT NULL, root_path TEXT)`
		insertFolder = `INSERT INTO Folders VALUES (?, ?, ?, ?)`
	}
	statements := []string{folders, `CREATE TABLE Tracks (track_id INTEGER PRIMARY KEY, folder_id INTEGER NOT NULL, filename TEXT NOT NULL,
	        title TEXT, artist_name TEXT, album_title TEXT, album_artist_name TEXT, track_number INTEGER, disc_number INTEGER, year INTEGER)`}
	for _, s := range statements {
		if _, err := db.Exec(s); err != nil {
			t.Fatal(err)
		}
	}
	type folderRow struct {
		id, parent int64
		name       string
		root, real any
	}
	for _, f := range []folderRow{
		{1, 0, "Björk", "/volumes/music/björk", "/Volumes/Music/Björk"},
		{2, 0, "Comps", "/volumes/music/comps", "/Volumes/Music/Comps"},
		// Stored by an old version without a path of their own: one NULL, one empty.
		{3, 2, "Split", nil, nil},
		{4, 3, "Disc 2", "", ""},
	} {
		parent := any(f.parent)
		if f.parent == 0 {
			parent = nil
		}
		args := []any{f.id, parent, f.name, f.root, f.real}
		if !withActualPath {
			args = args[:4]
		}
		if _, err := db.Exec(insertFolder, args...); err != nil {
			t.Fatal(err)
		}
	}
	for _, r := range [][]any{
		// track_id, folder_id, filename, title, artist, album, album artist, number, disc, year
		{1, 1, "01.mp3", "Hunter", "Björk", "Homogenic", "Björk", 1, 1, 1997},
		{2, 1, "02.mp3", "Jóga", "Björk", "Homogenic", "Björk", 2, 1, 1997},
		{3, 2, "05.mp3", "Mountain Of Misery - High Above The Mount", "WEEDIAN", "Trip to Poland", "WEEDIAN", 5, 1, 2025},
		{4, 2, "07.mp3", "Untitled", "Various", "Split", "Autechre", 7, 1, 1994}, // the band only as album artist
		{5, 2, "08.mp3", "Sông", "Mộ", "Đêm", "", 8, 1, 2020},
		{7, 2, "09.mp3", "Intro", "Cor de Lux", "Media", "", 1, 1, 2023},
		{8, 2, "10.mp3", "Live", "Cor de Lux & Friends", "Incorporeal Visions Deluxe", "", 1, 1, 2024},
		{9, 2, "11.mp3", "Φως", "Ος", "Νύχτα", "", 2, 1, 2022},                 // a final sigma
		{6, 4, "01.mp3", "Deep Inside", "Legacy", "Old Split", "", 1, 2, 2001}, // in a nested folder without a path
	} {
		if _, err := db.Exec(`INSERT INTO Tracks (track_id, folder_id, filename, title, artist_name, album_title, album_artist_name,
		                      track_number, disc_number, year) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)`, r...); err != nil {
			t.Fatal(err)
		}
	}
	return path
}

func titlesOf(found []track) []string {
	var out []string
	for _, t := range found {
		out = append(out, t.title)
	}
	return out
}

func TestSearch(t *testing.T) {
	for _, withActualPath := range []bool{true, false} {
		path := fixture(t, withActualPath)
		cases := []struct {
			query string
			in    scope
			exact bool
			want  []string
		}{
			{"bjork", 0, false, []string{"Hunter", "Jóga"}},
			{"bjo", 0, false, []string{"Hunter", "Jóga"}},      // the start of a word
			{"jork", 0, false, nil},                            // not its middle
			{"mo", artists, false, []string{"Sông"}},           // Mộ, without its marks
			{"autechre", artists, false, []string{"Untitled"}}, // an album artist only
			{"mountain of misery", 0, false, []string{"Mountain Of Misery - High Above The Mount"}},
			{"mountain of misery", artists, false, nil}, // the title does not count there
			{"mountain of misery", titles, false, []string{"Mountain Of Misery - High Above The Mount"}},
			{"mountain trip", albums | titles, false, []string{"Mountain Of Misery - High Above The Mount"}}, // fields combine
			{"homogenic", albums, false, []string{"Hunter", "Jóga"}},
			{"hunter", albums, false, nil},
			{"bjork homogenic", 0, false, []string{"Hunter", "Jóga"}},
			{"bjork poland", 0, false, nil},                                                  // every word, not any
			{"misery high", 0, false, []string{"Mountain Of Misery - High Above The Mount"}}, // across punctuation
			{"cor de lux", artists, false, []string{"Live", "Intro"}},
			{"*lux*", albums, false, []string{"Live"}},
			{"*lux", albums, false, nil}, // a wildcard matches a whole word
			{"*luxe", albums, false, []string{"Live"}},
			{"j?ga", titles, false, []string{"Jóga"}},
			{"hom*c", 0, false, []string{"Hunter", "Jóga"}},
			{"hom*", albums, false, []string{"Hunter", "Jóga"}},
			{"homo?", albums, false, nil},                    // a whole word, not its start
			{"cor de lux", artists, true, []string{"Intro"}}, // a whole field, not one starting so
			{"COR-DE-LUX", artists, true, []string{"Intro"}}, // compared word by word
			{"cor de lux*", artists, true, []string{"Live", "Intro"}},
			{"cor de", artists, true, nil},
			{"ΟΣ", artists, true, []string{"Φως"}}, // Σ and ς fold alike
			{"φωσ", titles, false, []string{"Φως"}},
			{"trip to poland", 0, true, []string{"Mountain Of Misery - High Above The Mount"}},
			{"trip to poland", titles, true, nil},
		}
		for _, c := range cases {
			found, err := search(path, words(c.query, c.in, c.exact))
			if err != nil {
				t.Fatalf("search(%q): %v", c.query, err)
			}
			if got := titlesOf(found); !slices.Equal(got, c.want) {
				t.Errorf("actual_path %v: search(%q, %d, exact %v) = %q, want %q", withActualPath, c.query, c.in, c.exact, got, c.want)
			}
		}

		// The folder as it is on disk where the library knows it, else the normalised path.
		found, _ := search(path, words("hunter", 0, false))
		want := "/Volumes/Music/Björk"
		if !withActualPath {
			want = "/volumes/music/björk"
		}
		if len(found) != 1 || found[0].folder != want {
			t.Errorf("actual_path %v: folder = %v, want %q", withActualPath, found, want)
		}

		// A folder stored without a path is its parent's path and its own name, up to one that has a path.
		found, _ = search(path, words("deep inside", 0, false))
		comps := "/Volumes/Music/Comps"
		if !withActualPath {
			comps = "/volumes/music/comps"
		}
		if want := filepath.Join(comps, "Split", "Disc 2"); len(found) != 1 || found[0].folder != want {
			t.Errorf("actual_path %v: nested legacy folder = %v, want %q", withActualPath, found, want)
		}
	}
}

func TestSearchReportsAMissingDatabase(t *testing.T) {
	if _, err := search(filepath.Join(t.TempDir(), "missing.db"), words("x", 0, false)); err == nil {
		t.Error("a missing database is not reported")
	}
}

func words(typed string, in scope, exact bool) query {
	q, _ := parseQuery(typed, in, exact)
	return q
}

func TestParseQueryRefusesNothingToSearchFor(t *testing.T) {
	for _, typed := range []string{"", "  ", "- / &"} {
		if _, ok := parseQuery(typed, 0, false); ok {
			t.Errorf("parseQuery(%q) accepted", typed)
		}
	}
}
