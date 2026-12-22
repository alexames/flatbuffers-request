# Request language

## Reading a buffer

Use get or exists with a resolved Path and an aligned span, or with the
schema, span and textual path. Invalid paths and sources are errors. A valid
path through an absent parent or missing element has no stored value. An
omitted scalar on a present table supplies its schema default unless it is
optional. Inspect stored to distinguish an explicitly stored default.
String views borrow the input. Object descriptors borrow the schema.
Sequence reports the element count.

Read paths can index scalar and struct elements of `vector64` fields.
Lengths are 64-bit, while path indices remain unsigned 32-bit values.
An out-of-range index resolves but has no stored value. The edit grammar
still rejects element writes and deletes and whole-vector replacement.
Deleting the entire field remains supported when optional.

## Paths in C++

resolvePath returns the original spelling and numeric offsets, final field,
element type and reflected object where applicable. Paths borrow the schema.
Compare paths within the same schema instance. Use append with a relative
field name or bracketed index. Equality compares resolved offsets, so index
01 equals index 1. Resolution checks the schema independently of stored data.

## Keyed vectors

When a vector of tables or structs has a `(key)` field, `edit` and
`editInto` require new or changed key sequences to be nondecreasing in
the finished document. Equal keys are allowed. Generated `LookupByKey`
may return any matching element. Descending keys, floating-point NaNs and
strings containing a NUL give `Refused` for a changed sequence. Omitted
scalar keys use their schema defaults, including in padding. For example,
given keys [1, 2], writing an element at index 4 with key 9 would leave
[1, 2, 0, 0, 9] and fails.

Edits never reorder elements to repair keys. Each patch operation sees the
indices left by earlier operations, including shifts after deletion. A patch
can temporarily break ordering if it restores it before completion. An
existing unsorted sequence can be repaired, left unchanged or shortened
by keeping a subsequence in its original order. Comparisons use the same
field path and union members. When inserts or deletes shift a surviving
element, its descendants are compared with that element's original
position, even across nested patches. Inserted elements have no original
position and must satisfy ordering throughout their new subtrees.
This permits unrelated edits and changes to non-key data.
Structural verification, copying and low-level
builder APIs leave ordering to the caller.

## Syntax

A request is a single top-level operation. The operations are `put`, `insert`,
`patch`, and `delete`. Whitespace between tokens is insignificant.

```ebnf
request     = operation ;
operation   = put | insert | patch | delete ;
insert      = "insert" path value ;

put         = "put"    path value ;
delete      = "delete" path ;
patch       = "patch"  [ path ] "{" [ operation { ";" operation } ] "}" ;

path        = segment { "." segment } ;
segment     = field-name [ "[" index "]" ] [ "." union-member ] ;
value       = json-scalar | json-string | json-object | json-array
            | enum-name ;
```

`field-name` and `union-member` are identifiers from the target schema.
`enum-name` is a bare identifier declared by the enum a value is written to,
anywhere a scalar of that enum is expected, including list elements and
struct members. `index`
is a non-negative decimal integer that fits 32 bits; a sign, a bracket that does
not hold a whole index, and an index into something that is not a vector or an
array are refused. Put, insert and delete require whitespace before the path. Put and insert require
whitespace between its path and value, even after a closing bracket.
Embedded NULs are invalid. Nothing may follow the operation but whitespace.

`value` is parsed as JSON against the field's type:
tables, union members and lists of tables are checked against the reflected
field types before FlatBuffers converts the JSON. The same scalar rules
apply inside nested objects, structs and arrays. For example, `b:2`,
`i32:"21"` and `f32:1e39` fail with `InvalidValue`. An enum, whether a
direct put, a vector element, a struct member or inside table JSON,
accepts its ordinal or one declared name, quoted or bare: `put color Green`,
`put color_vector [Blue, 4]`. Names are case-sensitive, and an undeclared
name gives `InvalidValue`. A direct put stores the name's value, so its
wire form and description match the ordinal spelling. Combined flag names are
unsupported. Use a numeric mask instead. Union discriminators can name a member, as in
`{number_type:"Integer",number:{value:3}}`. A non-`NONE` union tag needs
a matching value. A nonempty tag vector needs a values vector of the
same length with matching entries. Other values are encoded
directly as FlexBuffers.

Table JSON stores explicitly supplied scalars, including ordinary default
values and negative zero. Omitted scalars remain absent. This applies to
nested objects, table lists and inserted tables. See the [API guide](api.md#scalar-defaults)
for a reflection schema limitation affecting large unsigned defaults.

In table JSON, supply `nested_flatbuffer` and `flexbuffer` fields as arrays
of bytes representing an already serialized document. For example,
`put box {flex:[1,4,1]}` stores a FlexBuffers integer. `describe` emits
the original bytes. Object shorthand and scalar shorthand are unsupported.
Compile the reflection schema with `--bfbs-builtins` to retain these
attributes. With that metadata, malformed embedded documents such as
`{flex:[1,2]}` fail construction with `InvalidValue`. Without it, the
fields behave like ordinary byte vectors.

## Editing incomplete text

The standalone fbrequest/Tokens.hpp header provides constexpr tokenize.
In 0.7, spaces, tabs, carriage returns and line feeds separate words.
Earlier versions treated only spaces as separators. A patch opening brace
starts the value even without a preceding space. For `patch{}` the path
is empty. For `patch child{...}` it is `child`. All slices borrow the input.
The value includes every byte from its first non-whitespace byte through
the end, including trailing whitespace. Its byte offset equals the input
length when there is no value.
This intentionally accepts incomplete input so editors can rewrite values
without disturbing surrounding formatting. Never use it for validation.

## Inspecting text

The schema-free split function borrows the operation, path and value from a
single request. A patch includes its braces in the value. Keep the original
text alive. Splitting checks token boundaries and path spelling only. Parse
against the schema to validate field types and values.

## Diagnostics

The C++ parse function returns an owning Request or an Error. Use the code
for control flow and message for display. Position counts bytes from the
start of the input. Path is relative to the enclosing patch. Operations
lists the zero-based child indices from the outermost patch inward.

## Values

A value is checked against the scalar, string, struct, vector or array it is
written as, wherever that is: a field, a vector element, a struct member, an
element of an array in a struct, a member named in a struct's map, a member
of an element of a vector of structs, or an element of a whole vector or
array. Anything else is refused.

| Target | Takes |
|--------|-------|
| bool | `true`, `false`, `0` or `1`. |
| integer, enum | An enum also takes one declared name, quoted or bare. A whole numeral, decimal or `0x` hex, with an optional sign, within the target's width: `put i8 300`, `put ui8 -1` and `put color 256` are refused, not wrapped. A uint64 takes all of `0` to `18446744073709551615`. A fraction, an exponent (`1e2`), a bool or a non-finite value is not an integer. |
| float32 | A decimal numeral that rounds to a finite float32, including whole numbers beyond 64-bit integer range and exponent notation. `1e39` is refused. Also accepts `inf`, `infinity` or `nan` with an optional sign. |
| float64 | Any number a double holds, as for a float32. A numeral too large for a double (`1e309`) is refused; one too small for its type (`1e-400`) is written as the nearest value it holds, 0 or a subnormal. Hex floats (`0x1p3`) are not read. |
| string | A string quoted with `"` or `'`. Unescaped text must be valid UTF-8 without control characters. Escapes include `\"`, `\'`, `\\`, `\/`, `\b`, `\f`, `\n`, `\r`, `\t`, `\uXXXX` (a surrogate pair as two) and `\xXX` (one byte). |
| vector | A list of values its element takes, possibly empty, with an optional trailing comma. |
| array, struct | As [design.md](design.md) describes: a non-empty list no longer than the array, or a map naming only declared members, each at most once. |
| element of a vector of structs | A map as a struct takes, or `{}`, which names the element alone. |
| vector of structs | A list, possibly empty, of maps each naming every member of the struct exactly once: a nested struct by a map of the same form, an array by a list of exactly its length. |

Floating destinations round the original decimal once at the field width.
For a float32 destination, typed and serialized integers convert directly
to float32. Formatting prints the resulting float32 value, which may use
exponent notation. For example, a typed write of `UINT64_MAX` to `f32`
formats as `put f32 1.8446744e+19`.
Both `-0` and `-0.0` preserve negative zero. Hexadecimal integers such as
`0xFF` require an integer destination in both direct and table writes.

The byte escape in `put name "\xFF"` stores a single byte. Such strings
can round-trip through request formatting even when the resulting bytes
are invalid UTF-8. The [CLI](cli.md) cannot print those bytes as JSON.

A map's keys are quoted or bare names, and may not repeat. `null` is no
value, and comments are not read. A numeral may not run on into other text
(`put i32 5abc`, `put f32 1.5f`), and nothing may follow a value but
whitespace, or the `;` or `}` of a patch.

## Paths

A path navigates from the root table (or, inside a `patch`, from the patched
object) to a target field:

| Path | Selects |
|------|---------|
| `health` | a scalar/string field on the current object |
| `player.stats.health` | a field nested through sub-tables |
| `scores[2]` | element 2 of a vector |
| `number.Integer` | the `Integer` member of a `number` union |
| `number.Integer.value` | a field inside the active union member |
| `history[0].label` | a field inside a vector element |

A path never names a union's `_type` discriminator, nor a vector of unions'
`_type` vector: each is written only with the union beside it, so a request
naming one is refused. A union is switched with `put <union>.<member> ...` and
cleared with `delete <union>`.

An index into a fixed-length array must be less than its length. A `put` (and a
`patch`) may not index a vector so far that the vector, grown to reach it,
would be larger than a flatbuffer can hold. The apply counts what the
caller's builder already holds against that bound too, alone or in a patch,
and refuses a put past it; a put it applies grows the vector it names.

## insert

`insert scores[1] 20` turns `[10,30]` into `[10,20,30]`. Index zero
prepends and the current length appends. In a patch, later operations
use the shifted indices. The parent must exist. An absent vector on a
present table has length zero. An index past the end gives `InvalidPath`
at checked application. A missing parent gives `NotStored`.

Use one complete element. Struct maps must include all fields and fixed
array elements. For a union vector, name a table member as in
`insert choices[0].Item {id:1}`. You cannot insert into a fixed array,
a wide vector or a discriminator vector. The final key order must be
nondecreasing. See [insertion and replay](insertion.md).

## put

`put <path> <value>` writes `value` at `path`.

- **Scalars / strings:** `put health 100`, `put name "Aria"`.
- **Tables:** `put player {"level": 3, "name": "Aria"}` (JSON object).
- **Union members:** `put number.Integer {"value": 9}` — sets both the union
  value and its type discriminant. A path stopping at the union
  (`put number {...}`) names no member, and is refused. `NONE` holds no table,
  so a path naming it (`put number.NONE {}`, `delete number.NONE`) is refused,
  and so is a path into a member that is a struct.
- **Whole vectors:** `put scores [1, 2, 3]`, `put names ["a", "b"]`.
- **Vector elements:** `put scores[4] 9`. Intermediate elements are created:
  scalar vectors zero-pad, string vectors pad with `""`, table/union vectors pad
  with empty elements (a union vector's padding is its first member). Setting
  an out-of-range index grows the vector, and an element of a vector the
  buffer does not store creates it, along with any table on the path to it.
- **Vectors of structs:** `put struct_vector[1].i8 5` writes a member of an
  element, through nested structs and into an array
  (`put holder_vector[1].inner.arr[2] 7`); `put struct_vector[1] {"i8": 5}`
  writes the members a map names, keeping the rest of the element; and
  `put struct_vector[2] {}` appends a zeroed element where the vector holds
  two. A vector of structs grows as any vector does, zero-padding, and pads
  a new element's unnamed members with zero. `put struct_vector [{...}]`
  replaces every element, each naming every member; see
  [design.md](design.md#vectors-of-structs). An element of an array of
  structs is not written.

Intermediate objects along the path are created as needed, so
`put a.b.c 1` on an empty table yields `{"a":{"b":{"c":1}}}`.

## delete

`delete <path>` removes what `path` selects:

- a scalar/string/table/union field (removed entirely); `delete number` and
  `delete number.Integer` both clear a union holding an Integer,
- a whole vector (`delete scores`),
- a single vector element (`delete scores[1]` — later elements shift down);
  for a vector of unions, `delete number_vector[1]` or
  `delete number_vector[1].<the member it holds>`,
- a field *inside* a sub-object, union member, or vector element.

A delete names something the buffer stores, or it builds nothing: deleting an
absent field, an element past the end of a vector, an element of an absent
vector, anything inside a table or union the buffer does not store, a union
member other than the one stored, or a field of one, answers **`NotStored`**
(see [Applying a request](#applying-a-request)). A caller treating delete as
idempotent keeps the buffer it had.

A member of a struct, an element of an array in one, and a member of an
element of a vector of structs cannot be removed individually: a struct has no
way to record that a member is absent. The parser refuses such a delete
(`delete scalars.i8`, `delete struct_vector[0].i8`,
`delete nested.structs[1]`), whether or not the buffer stores the struct. A
`put` of a struct member does apply; see [design.md](design.md).

## patch

`patch [<path>] { <op> ; <op> ; ... }` applies a sequence of operations to the
object at `<path>`, threading the result of each into the next. This lets one
request carry several independent edits, or edit a sub-object without restating
its path each time.

```text
patch { put i8 99 ; put i16 88 }              # two puts on the root
patch player { put level 3 ; delete title }   # edits scoped to `player`
patch a { patch b { put x 1 } }               # nested patches
patch player { }                              # empty patch: a copy
```

An omitted path (`patch { ... }`) patches the current object directly. Each
inner operation's path is relative to the patched object.

A patch is all or nothing. Each operation is checked against the table the
operations before it left. The patch answers `Refused` where any operation is
`Refused`, and otherwise `NotStored` where any is `NotStored`; for either it
builds nothing, so `patch { put i8 1 ; delete i16 }` on a buffer without
`i16` writes no `i8` either. A caller that treats a delete of something absent
as success keeps its source only for a lone `delete`: a patch answering
`NotStored` made none of its edits. An empty patch names no edit, and is
applied as a copy, where its path is one a patch takes.

The patched object must be a table or a struct that a `put` could reach,
an element of a vector of structs included
(`patch struct_vector[1] { put i8 5 ; put i16 6 }`): a whole vector, an array
of structs or an element of one, and a union with no member named are
refused, even for a patch holding only deletes or none. The apply refuses a
hand-built patch stopping at one too.

## Applying a request

`tryApplyRequest` answers what applying a request came to, and builds the new
root into the caller's builder only where it is `Applied`:

| Outcome | Meaning |
|---------|---------|
| `Applied` | Every operation made the edit it names. A put of the value a field already holds is applied. |
| `NotStored` | An insert has a missing ancestor. A delete names something the buffer does not store. Nothing is built. |
| `Refused` | An operation cannot make the edit it names, whatever the buffer stores, or would copy, unedited, something no copy can keep as it was: a union payload stored under NONE or under a member its union does not declare, a vector of unions whose discriminants do not pair with its elements, a discriminant stored without its union, or a field the schema does not declare (see [design.md](design.md#copying-what-a-request-does-not-edit)). Nothing is built. The parser refuses each request of the first kind; a hand-built one can still carry one. |

## Examples

These are drawn from the test suite ([test/FlatbufferRequestTest.cpp](../test/FlatbufferRequestTest.cpp)):

| Initial | Request | Result |
|---------|---------|--------|
| `{}` | `put object.i8 99` | `{"object":{"i8":99}}` |
| `{}` | `put number.Integer {"value":99}` | `{"number_type":"Integer","number":{"value":99}}` |
| `{"i32_vector":[10]}` | `put i32_vector[2] 99` | `{"i32_vector":[10,0,99]}` |
| `{"i8":5,"i32":10}` | `delete i8` | `{"i32":10}` |
| `{"scores":[1,2,3]}` | `delete scores[1]` | `{"scores":[1,3]}` |
| `{}` | `patch { put i8 99 ; put i16 88 }` | `{"i8":99,"i16":88}` |

## Required fields

Deleting a required field returns `RequiredField` during parsing, typed
construction, or checked replay. This includes naming a member of a required
union, since deleting that member clears the field. Removing an element from a required
vector is allowed because the vector itself stays stored.

Verification checks that every required field is stored. An edit cannot
delete one, synthesize a table missing a required sibling, or pad a vector
with incomplete tables. Supply a complete table when adding such an element.
Each step of a patch must satisfy these rules, even if a later step would
restore the field.
