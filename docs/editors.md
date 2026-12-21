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

The proposed read extension is to accept `u.Text` and `u.Point.x`
in the same resolver as table selectors. Return a missing result on
selector mismatch and retain the active tag at the selector itself.
Struct navigation starts at the stored member address. A string ends the
path. These extensions grant no new write permissions. Until supported,
disable individual struct-member widgets for such a union. Editing the
containing field and selecting a different table alternative follow
existing write rules.

## Lifetime and API decision

The schema owns names and definitions. A path owns its spelling and
offsets. The document owns string data through its backing bytes. Keep
all owners alive and unchanged while using their borrows. Reuse schema
paths across edits, but refresh the document view, field presence,
string values and every index after editing or swapping storage.

Keep enumeration and duplicate selection as editor policies. A generic
library lookup would need an ordering guarantee, a key type and a
duplicate policy. The example implements the linear scan without adding
another public result type. Extending read selectors fills the remaining
navigation gap without a second inspection interface.
