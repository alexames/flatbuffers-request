# Reflected document editors

The [working example](../examples/installed/editor.cpp) uses the existing
`DocumentView`, `Path` and `ReadResult` API. Run the `ReflectedEditor`
CTest in the installed consumer. It verifies the input once, lists the
stored fields of a row, distinguishes a missing parent from an empty
selection, and edits one unambiguous match. Output verification applies
to the new document.

## Stored fields

Read the parent and check `stored` before visiting `Object::definition`.
For the root, start at `document.schema().root_table()`. Visit fields in
reflected order. Skip the generated union discriminator and use
`activeMember` on the value field. Resolve a child with `Path::append`.
Show only `exists` results that are true in a stored-fields panel. Use
`get` instead when a widget also needs the value.

A present table can omit a scalar with a declared default. Display the
effective default in a form, but leave its presence checkbox clear.
An explicitly stored default is present. An omitted optional scalar
has no value. Every member of a present inline struct is stored. An
absent parent disables the panel entirely. Do not invent defaults below
it. An empty table and an absent table are distinct states.

## Keyed rows

Read the sequence length and find its element definition's `key` field.
Use the declared scalar default for an omitted key. Compare signed and
unsigned integers without narrowing. Strings compare by contents and
length. The example specializes this policy to signed integer keys.
A generic widget would also handle the remaining scalar types and reject
unordered floating-point keys such as NaN.

Return **all** matching indices in document order. Zero matches on a
reachable vector gives an empty selection. Disable the widget for a
missing vector or parent. Report an invalid path, wrong key kind or
schema mismatch separately in an editor that accepts arbitrary schemas.
Keep duplicates visible and require explicit selection before modifying
one. The example edits only a unique match.

Verification does not certify key ordering. The example scans the entire
vector so the unsorted keys `[4,0,4]` produce indices `[0,2]` for key 4.
For many searches, build a per-document index mapping each key to a list
of indices. A sorted index may use equal ranges once order has been
established. A changed keyed vector must satisfy checked edit ordering.
Never sort the display model in place and reuse its indices for writes.

## Union alternatives

Read `u` or `us[1]` first. Check `activeMember` for the actual tag and
its `union_type()` for the type. Distinguish a reachable `NONE` from
an unreachable union with no descriptor. A string value is already a
borrowed `std::string_view`. A table or struct yields an `Object` with
a borrowed definition. Keep aliases distinct by tag even when they name
the same object.

Read a string with `u.Text` and a struct field with `u.Point.x`.
A string ends the path. A mismatched selector returns a missing value.
Read the selector itself to inspect the actual tag. Only table alternatives
support writes through a selector, so keep individual struct-member
widgets read-only.

## Typed reads and navigation

The installed editor's `readScore` checks the result of `get` before
interpreting its variant. For this signed integer widget, the four
outcomes require different actions.

| Outcome | Widget behavior |
| --- | --- |
| Stored number | Display the value and enable reset. |
| Reachable default | Display the number with reset disabled. |
| Missing parent | Disable editing. An optional scalar can also lack a value, so check the parent separately for that schema. |
| Wrong alternative or foreign path | Report a type or schema error. |

For a known enum field, follow `field().type()->index()` into the
schema's enum definitions and look up the ordinal by value. A sparse
ordinal need not equal its position. The example uses an unsigned
byte enum and checks the width before converting to the lookup key.
An editor that permits unnamed ordinals can display the number itself.

A row read from the list is itself a view. Call `get` on it to read its
fields without composing a path for every cell, as `matchingRows` does. Compose
a path when you need to edit.

Keep the parent path when descending into a row. Append the member
name, check ancestry, and reuse that parent for the breadcrumb and the
patch scope. Use the document's schema and pass the resolved child to
the builder so schema identity is checked. Passing only a path's text
would lose its original schema identity.

## Lifetime and API decision

The schema owns names and definitions. A path owns its spelling and
offsets. The document owns string data through its backing bytes. Keep
all owners alive and unchanged while using their borrows. Reuse schema
paths across edits, but refresh the document view, field presence,
string values and every index after editing or swapping storage.

Keep enumeration and duplicate selection as editor policies. A generic
library lookup would need an ordering guarantee, a key type and a
duplicate policy. The example implements the linear scan without adding
another public result type.

Keep the score adapter local. A generic scalar getter would still need
to expose storage and absence, while numeric conversion and handling
unknown ordinals depend on widget policy. Existing descriptors and
`std::get_if` cover exact reads. Retaining a navigation stack avoids
having to define whether the parent of a selected union member is its
union or the owning object. A resolved patch scope could avoid parsing
the parent's text again. The example pays this cost once per patch.
Defer a new constructor until repeated scope resolution is measurable.
