# Skins

A skin decides how TVF's screens look **and** how they are laid out. It is a
directory of JSON files (and its fonts) under `res/skins/<id>/`; no code is
compiled for it. The code of a screen only hands named values to the skin
engine (`src/ui/skin.c`) - "the channel's name is ...", "the programme is 43 %
through" - and the skin says which of them it shows, where and in which shape.

All screens are drawn by the skin (the screen protection, which is only a dark
cover, apart). The skins that come with TVF: **Classic** (the look TVF had
before there were skins; only the settings are arranged anew, with their
sections on the left), **Modern** (its arrangement with a look of today: a
skin of styles only, the layouts are Classic's), **Glass**, **Contrast** and
**Cinema**. Cinema is used until another one is chosen.

## Choosing a skin

- Settings, "Skin": **All screens**, and a choice for each group of them ("As
  the others" = no choice of its own). The page shows a choice at once (its own
  skin included); "Save" keeps it, without the restart other settings need,
  and leaving the page without saving brings back what was.
- Debug port (see DEVELOPMENT.md, "Testing without a remote"): `SKIN <id>`,
  `SKIN <group> <id>` and `SKIN reload` (reads the files again - edit a skin on
  the TV and look at the result). These are not stored.
- The stored settings are `ui.skin` and `ui.skin.<group>`.

The size of the lists (Settings, "Appearance": small 85 %, normal, large 115 %,
very large 130 %) and the hours of the time grid (2, 3 or 4) go with every
skin; OK on these rows shows the guide while they are chosen. They are stored
as `ui.size` and `ui.guide_span`; `SIZE <percent> [hours]` sets them over the
debug port.

Groups of screens: `banner` (banner, number, timeshift, message, busy, the turning dish),
`guide` (channel list and programme guide, the search in it), `list` (all services), `info`
(programme information), `radio`, `recordings` (the recordings and the dialog to
record) and `menu` (settings, selection lists, reception and scan).

A skin does not have to describe every screen: for a screen it has no layout
for, the skin it inherits from is asked, and at the end `classic`.

## Files of a skin

```
res/skins/<id>/
  skin.json        name, fonts, colours, styles
  <screen>.json    one layout per screen (banner.json, number.json, ...)
  fonts/           its TrueType files (static ones; variable fonts do not work)
```

### skin.json

```json
{
  "name": "Glass",
  "inherits": "classic",
  "fonts":  {"regular": "fonts/PlusJakartaSans-Medium.ttf", "bold": "fonts/PlusJakartaSans-Bold.ttf"},
  "colors": {"text": "#FFFFFF", "dim": "#FFFFFFC8", "accent": "text"},
  "styles": {"title": {"font": "50 bold", "color": "text"}}
}
```

- `inherits`: colours, fonts, styles and layouts that this skin does not have
  come from that skin. An inherited style is worked out with the colours and
  fonts of the skin that uses it: a skin of nothing but `colors` is a
  recoloured copy of its parent.
- Characters a font lacks are drawn with the font of the skin at the root of
  `inherits` (Classic's Lato: Cyrillic and Greek), bold with its bold one.
- `fonts`: a name of a face -> a file, relative to the skin's directory.
- `colors`: a name -> `#RRGGBB`, `#RRGGBBAA` or the name of another colour.
- `styles`: a name -> properties.

### Style properties

| Property | Value |
|---|---|
| `bg`, `bg_opa` | background colour, opacity 0-255 |
| `grad`, `grad_dir`, `grad_stops` | second colour of a gradient, `ver` (default) or `hor`, `[from, to]` 0-255 |
| `radius` | corner radius (a large value = a pill) |
| `border`, `border_color`, `border_opa`, `border_side` | width, colour, opacity, `left`/`right`/`top`/`bottom`/`full` |
| `outline`, `outline_color`, `outline_pad` | a line outside the box |
| `shadow`, `shadow_color`, `shadow_opa`, `shadow_x`, `shadow_y`, `shadow_spread` | blur width, colour, offset |
| `pad`, `pad_hor`, `pad_ver`, `pad_left` ... | inner space |
| `gap`, `gap_row`, `gap_col` | space between children in a flow |
| `margin_left` ... | outer space in a flow |
| `color`, `text_opa`, `font`, `letter_space`, `line_space`, `text_align` | text; `font` is `"<px> [face]"`, e.g. `"34 bold"` (face `regular` if none) |
| `opa` | opacity of the whole widget with its children |
| `image_recolor`, `image_opa` | images |
| `max_width`, `min_width`, `max_height`, `min_height` | limits |
| `clip_corner` | children are cut at the rounded corners |
| `arc_width`, `arc_color`, `arc_rounded` | spinner |
| `translate_x`, `translate_y` | shift |
| `extends` | the properties of another style first |

A colour with an alpha part sets the matching opacity too (`"bg": "#12141ED2"`).
An object named `focused`, `checked`, `disabled` or `pressed` inside a style
holds the properties for that state. It should not change a width (`border`,
`pad`): what is inside would move - give the border to all and let the state
change its `border_opa`.

What the renderer cannot do: blur. The video is in a plane of its own behind
the UI, so a skin can be translucent over the picture but cannot blur it.

## Layouts

A layout is a tree of nodes. Every node is an object:

| Key | Meaning |
|---|---|
| `type` | `box` (default), `label`, `rich`, `image`, `bar`, `spinner`, `list` |
| `id` | a name the code may look the widget up by (the banner: `bar`, `seek`) |
| `x`, `y`, `w`, `h` | pixels (the screen is 1920x1080) or a template with a value in it (`"{x}"`: pixels the code gives, followed as the value changes); `w` and `h` also `"content"`, `"50%"` of the parent or `"fill"` (from `x`/`y` on all the room in the parent, less `right`/`bottom`). A share of a parent that is itself as large as its content (no size, or `"content"`, and no `grow` in that direction) is taken as `"content"`, with a line in the log: LVGL could not lay the two out |
| `align` | `top_left`, `top_mid`, `top_right`, `left_mid`, `center`, `right_mid`, `bottom_left`, `bottom_mid`, `bottom_right`; `x`/`y` are then offsets |
| `right`, `bottom` | what `"fill"` leaves free after it |
| `zoom` | the share (0 to 1) of the size of the lists this node and what is in it go along with, see "Sizes" |
| `flow` | lays the children out: `row`, `column`, `row_wrap` |
| `main`, `cross`, `track` | in a flow: `start`, `center`, `end`, `between`, `around`, `evenly` |
| `gap` | space between the children of a flow |
| `grow` | in a flow: takes the room that is left (a weight) |
| `float` | not part of its parent's flow |
| `style` | names of styles, separated by blanks, or an object of properties |
| `style_if` | `{condition: style}`: styles that apply while the condition holds; of several, the later ones go before the earlier ones |
| `states` | `{"focused": condition, ...}`: states that are set while it holds |
| `visible` | a condition |
| `scroll` | `true`: what does not fit is scrolled to when the code asks for an item to be seen (the group selection) |
| `children` | nodes (not in a `list`: what is in it are its items) |
| `include` | the name (shorter than 32 characters) of another layout file of the skin in place of this node; `x`, `y`, `align` here move it. A layout that includes itself, also over others, is not built |

By type:

- `label`: `text` (a template), `long` = `dots` (cut with "..."), `scroll`,
  `clip`, `wrap`; `lines` (how many, with `dots`, `scroll`, `clip`; default 1)
  or `max_lines` (as high as its text, up to so many). Without `long`, or with
  `wrap`, the label wraps its text and grows with it. `case` = `upper`. `fit` =
  `[{"font": "34 bold", "lines": 2}, {"font": "28 bold", "lines": 3}]`: steps
  the text goes through until it has room in the width `w` (a number); what is
  too long for the last one ends in dots. Such a label is as wide as its text,
  or always as wide as `w` with `"fixed": true`.
- `rich`: one text of several `spans`, each `{"text": template, "style":
  styles}` with the text properties of its styles (`color`, `text_opa`,
  `font`, `letter_space`); what a span leaves out is the node's. `long` and
  `lines` as for a label (default one line, cut with "...").
- `image`: `src` (a template for a URL), `fit` = `contain` (default), `cover`,
  `stretch`, `center`; `loaded` = the name of a value the engine sets to 1 while
  the picture is there and to 0 while it is not (no URL, still loading, failed) -
  for what stands in for it: `"visible": "!logo.ok"`; it is one value for the
  screen (in the template of a list: the picture answered last decides for all
  items), and `src` does not use it. An image without its
  picture is not shown. `transient`: true for large pictures that change often
  (only the last few stay in memory). `picture` instead of `src`: a picture the
  code has itself, by its name (`slide` of the radio screen).
- `bar`: `value` (the name of a value 0-1000), `indicator` (style of the filled
  part), `indicator_if`.
- `spinner`: `ms` (one turn), `arc` (degrees), `indicator`.
- `list`: `items` (the name of a list), `templates` = `{kind: node}`: one node
  per item, by the kind the code gave the item. A list is also a flow. A list
  inside a template is a list of that item (the cells of a row); its values
  are first the fields of its own item, then those of the item around it.

A font named `"14 symbols"` (or `"22 symbols"`) is the set of symbols LVGL
brings along, for texts that are symbols only.

The root node may have `params`: numbers the code of the screen lays things
out by (see the values of the screen, and "Sizes" for those that come of a
list), and `show` and `hide`: `{"ms": 200, "fade": true, "x": 0,
"y": 36}` - the view fades and/or moves in from that offset (and out to it).
Opacity and translation of the root belong to showing and hiding: a style of
the root does not set them.

### Sizes

The viewer chooses how large the lists are. A layout whose root has a `zoom`
goes along with it; one without stays as it was designed. `zoom` is a share:
with `1` everything in the node - fonts, places, sizes, padding - grows by all
of the chosen size, with `0.5` by half of it, with `0` not at all; a node
without it has that of its parent. The layouts of TVF take `0.5` for the frame
(heads, details, hints) and `1` for the rows. No text is made smaller than 18
pixels (what is designed smaller stays).

What grows needs room, so such a layout says where things end and not how wide
they are: `"100%"`, `"fill"` with `right` and `bottom`, and `align` for what
belongs to the right or the bottom edge. `fill` needs a parent whose size is
known before it is laid out (a number, `"100%"` or `"fill"`, not `"content"`
or `grow`).

The rows of a page: a list with `row_h` (the height a row is designed for) and
a height of its own shows as many rows as fit and stretches them to fill it;
the template takes the result with `"h": "row"`. The code asks for the number
by `params`: `"rows": "@rows.count"` is the number of rows of the list `rows`,
`"prog_w": "@marks.width"` the width of the list `marks`.

```json
{"type": "box", "w": "100%", "h": "100%", "zoom": 0.5, "params": {"rows": "@rows.count"}, "children": [
  {"type": "box", "x": 72, "y": 136, "w": "fill", "right": 72, "h": "fill", "bottom": 138, "children": [
    {"type": "list", "items": "rows", "zoom": 1, "w": "fill", "h": "fill", "row_h": 92, "gap": 10, "flow": "column",
     "templates": {"row": {"type": "box", "w": "100%", "h": "row", "children": []}}}]}]}
```

### Templates and conditions

- In a `text` or `src`: `{key}` is a value (inside a list template first a
  field of the item, then a value of the screen), `{@Text}` is a text of the
  UI in the user's language (its English form; add it to `res/lang/*.json`).
- A condition: `key` (set, and not `0`), `!key`, `key=text`, `key!=text`,
  `key<N`, `key>N` (numbers; `key>Npx`: a measure that grows with the size),
  several joined with ` & `.

### Values of the screens

| Screen | Values |
|---|---|
| `banner` | `ch.num`, `ch.name`, `ch.logo` (URL), `clock`, `date`, `now.time`, `now.title`, `now.sub`, `now.plot`, `now.left`, `now.progress` (0-1000), `next.time`, `next.title`, `video`, `rec` (a recording plays), `seek.on`, `seek.text`, `rx.on`, `rx.provider`, `rx.snr`, `rx.signal`, `rx.snr_v`, `rx.signal_v` (0-1000), `rx.level` (1 good, 2 weak, 3 bad), `rx.ca`, `rx.ca_failed`, `rx.via`; list `audio` (kinds `item`, `current`; field `text`) |
| `number` | `digits` |
| `tshift` | `l1`, `l2` |
| `message` | `text`, `error` |
| `busy` | - |
| `guide`, `search`, `list`, `recordings`, `recdlg`, `info`, `radio`, `choice`, `settings`, `server`, `spectrum` | see below |
| `dish`, `dish_page` | `title`, `sub`; the box `sky` is where the code draws the dish. `dish` is the small picture above the live picture, `dish_page` the one above the page for reception and the spectrum |

The guide (`guide.json`) is one screen with two views, the channel list with
the programme now and next and the time grid (`grid` = 1).

- Values: `group` (the group of the selection), `grid`, `loading`,
  `hint.view`, `hint.long` (texts of the key hints, which the skins have in a
  layout of their own, `guide_keys.json`), `now.on`, `now.x` (the
  now line: pixels into the programme area), `popup` (the group selection is
  open), `clock`, `date`, and of the selected row `sel.num`, `sel.name`,
  `sel.logo`, `sel.has` (a programme is known), `sel.time`, `sel.progress`
  and the parts of its description (below) as `sel.title` ...
- List `marks` (the time ruler, kind `mark`): `text`, `x`, `w`.
- List `rows` (kind `row`): `sel`, `group` (a group starts here: its name; empty
  in the first row while the value `group` is the same),
  `logo`, `num`, `name`, `on` (the channel playing), `region` (the row is a
  regional variant of the channel above it), `regions` (the hint "9
  regions", empty: none), `regions.open`; in the list view `now.time`,
  `now.progress`, `now.has`, `now.none`, `now.dim`, `next.time`, `next.none`,
  `next.dim` and the descriptions `now.title` ..., `next.title` ...
  The node with the id `prog` is the programme part of a row (the pointer
  tells channel and programme apart by it), `regions` the hint to click.
- List `cells` of each row (kind `cell`, the time grid): `x`, `w` (pixels,
  for `"x": "{x}"`), `time`, `active` (it runs now),
  `dim` and the description `title` ...
- A description is given in parts, for a `rich` text: `reg` (the mark of a
  regional programme), `rec` (the mark of a recording), `title`, `sep1`,
  `sub`, `sep2`, `plot` (the separators are empty where what follows is).
- List `groups` (kind `group`, the group selection): `label`, `sel`, `cur`.
- `params`: `rows` (rows of a page, at most 16; default 10) and `prog_w` (the
  width in pixels of the hours shown: `x` and `w` of the cells and the marks
  and `now.x` are counted in it; default 1500).

All services (`list.json`): `source`, `grouping`, `filter` (empty: none),
`view` (these two in one text), `kind`, `enc`, `lang`, `count`, `note` (a note
until the next key), `msg` (what stands there instead of the rows), `loading`,
`popup`, `pop.title`. List `rows` (kind `row`): `sel`, `group` (the label above
the first row of a group, else empty), `in` (the group it is in), `first` (of
its group or of the page), `lcn`, `name`, `provider`, `kind`, `hbbtv`, `mux`,
`network`, `facts` (the last ones in one line), `langs`, `ca`, `enc`
(encrypted), `channel` (a channel has it). List `groups` (kind `group`, the
selection window): `label`, `n`, `sel`, `cur`. `params`: `rows` (at most 16,
default 10). The key hints are texts in a layout of their own,
`list_keys.json`, because systems whose remotes have no coloured keys have another.

Search in the guide (`search.json`): `typing` (the keyboard is shown, else what was
found), `text` (with a mark at its end while it is typed), `all` (it looks in all the
texts) and `in` (where it looks, as a text), `count`, `msg` (what stands there instead of
the rows; while typing a note), `loading`, `recents` (how many of the last searches there
are), the key hints `k.red`, `k.green`, `k.yellow`, `k.blue` (empty: none; in a layout of their
own, `search_keys.json`), `foot`. The
keyboard is the list `keyrows` as in the settings, here with seven rows. List `recent`
(kind `word`): `label`, `sel`. List `rows` (kind `row`): `sel`, `day`, `time`, `now` (it
runs), `num`, `name`, `logo`, `rec`, `title`, `sep1`, `sub`, `plot`, `recorded`, `series`.
`params`: `rows` (at most 32, default 8).

Recordings (`recordings.json`): `folder` (the one that is open), `num`,
`count`, `pos` ("3 / 24"), `empty` (what stands there instead of a list),
`loading`; of the selected row `detail` (there is one), `icon`, `title`, `sub`,
`meta`, `meta2`, `tech`, `status`, `desc`, `progress` (0-1000, empty: none).
List `rows` (kind `row`): `sel`, `title`, `sub`, `icon`, `badge` (a folder: how
many are in it), `timers` (the folder of what is scheduled), `live`, `watched`,
`progress`. `params`: `rows` (at most 16, default 9).

The dialog to record (`recdlg.json`): `loading`, `empty`, `ch.num`, `ch.name`,
`ch.logo`; list `rows` (kind `row`): `sel`, `time`, `reg`, `rec`, `title`,
`sep1`, `sub`, `recorded`, `series`.

Programme information (`info.json`): `ch.num`, `ch.name`, `ch.logo`, `clock`,
`next` (the next programme is shown, not the one on now), `times`, `left`,
`has`, `progress`, `title`, `sub`, `meta`, `text`, `image`, `foot`, `hint`,
`reception` and the `rx.*` values of the banner. The box with the id `text` is
the one that is scrolled.

Radio (`radio.json`): `num`, `name`, `logo`, `tp` (it has traffic
announcements), `ta` (one is on), `pty` (the programme type) with `alarm` and
`test`, `play` (the song, by RT+), `text` (the RadioText), `now.time`,
`now.title`, `now.timed`, `now.progress`, `next`, `clock`; the picture `slide`
with the value `slide`. The box with the id `card` is put at another place every
minute: on an OLED nothing may stand still for hours, so a skin keeps
everything in it and the rest of the screen black. `params`: `margin` (of its
places, default 60), `banner_top` (after tuning the card stays above the
banner, default 668).

Selection list (`choice.json`): `title`, `text` (a few lines above the options,
empty: none); list `options` (kind `option`):
`label`, `sel`, `checked`.

Settings (`settings.json`): `note`, `foot`, `edit` (the keyboard is open),
`edit.num` (it is the one for numbers), `edit.title`, `edit.text`; list `rows`
of the kinds `header` (`label`), `item` (`label`, `value`, `sel`, `changed`,
`dim`, `choice`: left and right change it) and `action` (`label`, `sel`); list
`sections` (kind `section`): `label`, `cur` (the section of the rows), `sel` (the
keys are in this list; a skin without the list has only the rows); lists
`keyrows` (six rows of up to ten keys) and `padrows` (numbers: five rows of up to
three) of the kinds `keys` and `wide` (the last row) with a list `keys` in each
(kind `key`): `label`, `sel`. The boxes with the ids `osk` and `pad` are the two
keyboards: the row being edited is kept above them.

Reception and scan (`server.json`): `title`, `path` (what is open), `count`,
`note`, `msg` (in place of the rows), `foot`, the key hints `k.red`, `k.green`,
`k.yellow`, `k.blue` (empty: none), `d1`, `d2`, `d3` (lines about the selected row),
`run` (a scan or an LNB alignment runs) with `run.text`, `run.sub` and `run.bar` (0-1000,
how far it is), and `done` (a scan has ended: what came out).

- `table` (the rows are shown) with the heads `h.name`, `h.sub`, `h.c1`, `h.c2`,
  `h.c3`; list `rows` (kind `row`): `sel`, `name`, `sub`, `c1`, `c2`, `c3`, `bar`
  (0-1000, empty: none), `st` (`ok`, `warn`, `bad`, `busy` = waits, `run` = being scanned, `off`, empty: none),
  `action`. The number of rows on a page is the parameter `rows`.
- List `sections` (kind `section`): `label`, `cur`, `sel`.
- `sig` (one tuner is shown large): `sig.tuner`, `sig.mux`, `sig.cn`, `sig.cn_u`,
  `sig.lvl`, `sig.lvl_u`, `sig.cn_bar`, `sig.lvl_bar` (0-1000), `sig.best`,
  `sig.need`, `sig.state`, and the boxes `scope.cn` and `scope.lvl` for the graphs.
- `dish` (the dish is shown, in the box `sky`): `dish.at`, `dish.lon`,
  `dish.state`, `dish.sub`, `dish.on`, `dish.adjust` (it is turned by hand: `d2` and `d3`
  are shown as well).
- `edit` (something is typed) with `edit.num`, `edit.title`, `edit.text` and the lists
  `keyrows` and `padrows`, as in the settings.

Spectrum (`spectrum.json`): `title`, `state`, `run`, `run.text`, `run.sub`, `run.bar`, `note`, `msg`, `foot`, `k.red` ...
`k.blue`, `d1`, `d2`, `d3`; `graphs` (both polarisations, in the boxes `graph.H` and
`graph.V`) or `live` (the live view, in the box `graph.live`) with `lv.cn`,
`lv.cn_u`, `lv.best`, `lv.level`, `lv.peak`, `lv.lock`, `lv.locked`, `lv.window`.

With a remote without coloured keys, the `k.*` of these two pages stay empty, and `foot`
says that holding OK opens the menu with these actions.

What the code draws into a box itself (graphs, the dish) takes the skin's `colors`
`text`, `dim`, `accent`, `good`, `weak`, `bad` and `hint`. The layouts use the styles
`sv_*` of `classic/skin.json`; a skin that defines none of its own gets those with
its colours and fonts.

## Trying a skin on the PC

`tools/uitest` renders the UI without a TV (DEVELOPMENT.md): the commands
`skin:<id>` and `skin:<group>=<id>` choose a skin, `size:<percent>` the size
of the lists, `span:<hours>` the time the guide shows, `osd`, `rx`, `number`,
`tshift`, `toast`, `error`, `buffering`, `open` (the guide), `info`, `settings`, `recs`,
`rec`, `choice`, `radio`, `svc:<file>`, `server`, `dish` show the screens, `shot`
writes a picture; `wait:<ms>` and `snap` catch a transition half way. With
`UITEST_SIM=1` the clock is the tool's own, so two runs give the same pictures.
`UITEST_LANG=de` shows the texts of that language.

## For the code of a screen

```c
static skin_view *v;
v = skin_view_new("banner", parent, on_built, NULL);   /* the layout <skin>/banner.json */
skin_str(v, "ch.name", name);                           /* values: kept, shown where the skin uses them */
skin_fmt(v, "now.left", _("%d min left"), min);
skin_list_begin(v, "audio");                            /* a list: items of a kind, with fields */
int i = skin_list_add(v, "audio", current ? "current" : "item");
skin_item_str(v, "audio", i, "text", label);
skin_list_end(v, "audio");
skin_show(v, 1);
```

A list filled anew with items of the same kinds keeps its widgets (they show
the new fields); a field set after `skin_list_end` changes what shows it at
once (`skin_item_str/int/fmt`). The list of an item is named
`<list>.<index>.<name>` (`rows.3.cells`). `skin_item_at(v, list, x, y)` is the
item at a point of the screen, `skin_item_obj(v, list, index, id)` a widget of
an item, `skin_item_show(v, list, index)` scrolls it into view, and
`skin_param(v, name, default)` reads a number of the layout's `params`.
`skin_front(v)` brings a view before the others, and `skin_picture(v, key,
image)` gives it a picture the code has in memory.

The values stay with the view: when the skin changes, the widgets are built
anew and show the same. Widgets the code must reach (`skin_obj(v, "id")`) are
to be fetched again in the `built` callback, which runs after every build.
