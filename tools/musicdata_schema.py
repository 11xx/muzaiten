"""Compile the carriers' CDDL subset and registry into native shape tables."""

import json
from pathlib import Path
import re
import sys
import tarfile


TOKEN = re.compile(
    r'\s+|;[^\n]*|"(?:[^"\\]|\\.)*"|#6\.[0-9]+|\.regexp|\.size|\.\.|=>|'
    r'[0-9]+|[A-Za-z_][A-Za-z_0-9-]*|[{}\[\]()<>=?:,/*]'
)
NAME = re.compile(r"[A-Za-z_][A-Za-z_0-9-]*")
BUILTINS = dict(any="Any", tstr="Text", bstr="Bytes", uint="Uint", int="Int",
                bool="Bool", nil="Null")
CDDL = ("schema/mzt.cddl", "schema/mhm.cddl", "schema/mlb.cddl",
        "schema/mdm-records.cddl", "profiles/org.muzaiten/shapes.cddl")
ROOTS = (
    "header mhm-header mlb-header trailer section occurrence former artist work "
    "release_group release recording listing connection file artwork mark collection member "
    "history listen evidence link annotation ext version revision trace baseline proposal binding "
    "withheld id owned-token reorder-sort"
).split()


class Cddl:
    def __init__(self, text):
        self.tokens = []
        offset = 0
        while offset < len(text):
            match = TOKEN.match(text, offset)
            if not match:
                raise ValueError(f"unsupported CDDL near {text[offset:offset + 45]!r}")
            token = match.group()
            if not token.isspace() and not token.startswith(";"):
                self.tokens.append(token)
            offset = match.end()
        self.index = 0

    def peek(self):
        return self.tokens[self.index] if self.index < len(self.tokens) else None

    def take(self, pattern):
        token = self.peek()
        if token is None or not pattern.fullmatch(token):
            raise ValueError(f"expected {pattern.pattern}, got {token!r}")
        self.index += 1
        return token

    def eat(self, token):
        if self.peek() == token:
            self.index += 1
            return True
        return False

    def need(self, token):
        self.take(re.compile(re.escape(token)))

    def number(self):
        number = int(self.take(re.compile("[0-9]+")))
        if number >= 2**64:
            raise ValueError("CDDL integer outside uint64")
        return number

    def string(self):
        return json.loads(self.take(re.compile(r'"(?:[^"\\]|\\.)*"')))

    def items(self, parse, end):
        items = [parse()]
        while self.eat(","):
            items.append(parse())
        self.need(end)
        return tuple(items)

    def definitions(self):
        while self.peek() is not None:
            name = self.take(NAME)
            params = self.items(lambda: self.take(NAME), ">") if self.eat("<") else ()
            self.need("=")
            yield name, (params, self.expression())

    def expression(self):
        terms = [self.term()]
        while self.eat("/"):
            terms.append(self.term())
        return ("Choice", tuple(terms)) if len(terms) > 1 else terms[0]

    def member(self):
        if self.eat("*"):
            self.need("tstr")
            self.need("=>")
            return ("", False, self.expression())
        required = not self.eat("?")
        key = self.string() if (self.peek() or "").startswith('"') else self.take(NAME)
        self.need(":")
        return (key, required, self.expression())

    def term(self):
        token = self.peek() or ""
        if self.eat("{"):
            fields = self.items(self.member, "}")
            names = [key for key, _, _ in fields]
            if len(set(names)) != len(names) or len(names) > 64:
                raise ValueError("duplicate or too many CDDL members")
            return ("Map", fields)
        if self.eat("["):
            if self.eat("*"):
                item = self.expression()
                self.need("]")
                return ("Array", item)
            return ("Tuple", self.items(self.expression, "]"))
        if token.startswith("#6."):
            self.index += 1
            self.need("(")
            item = self.expression()
            self.need(")")
            number = int(token[3:])
            if number >= 2**64:
                raise ValueError("CDDL tag outside uint64")
            return ("Tag", number, item)
        if token.startswith('"'):
            return ("Literal", self.string())
        if token.isdecimal():
            low = self.number()
            high = self.number() if self.eat("..") else low
            if high < low:
                raise ValueError("descending CDDL range")
            return ("Range", low, high)
        name = self.take(NAME)
        args = self.items(self.expression, ">") if self.eat("<") else ()
        ref = ("Ref", name, args)
        if self.eat(".size"):
            if name != "bstr" or args:
                raise ValueError("unsupported .size base")
            return ("Size", self.number())
        if self.eat(".regexp"):
            if name != "tstr" or args:
                raise ValueError("unsupported .regexp base")
            return ("Pattern", self.string())
        return ref


def ref(name):
    return ("Ref", name, ())


def refine(expr, old, new):
    if expr == old:
        return new
    op, *args = expr
    if op in {"Choice", "Tuple", "Ref"}:
        return (*expr[:-1], tuple(refine(node, old, new) for node in args[-1]))
    if op == "Array":
        return (op, refine(args[0], old, new))
    return expr


def amend(defs, rule, member, old, new):
    params, (op, fields) = defs[rule]
    if params or op != "Map":
        raise ValueError(f"{rule} must be a plain map")
    updated = tuple((key, required, refine(value, old, new) if key == member else value)
                    for key, required, value in fields)
    if updated == fields:
        raise ValueError(f"expected refinement of {rule}.{member}")
    defs[rule] = ((), ("Map", updated))


def refine_carriers(defs):
    # CDDL names the wire types. These members also declare a specific TypeID
    # prefix or a SHA-256 width in their carrier or MDM specification.
    identities = {
        "header": {"playlist": "playlist", "origin": "origin"},
        "mhm-header": {"generation": "generation", "origin": "origin"},
        "mlb-header": {"generation": "generation", "origin": "origin"},
        "mhm-scope": {"listeners": "listener", "histories": "history"},
        "section": {"playlist": "playlist"},
        "occurrence": {"recording": "recording", "bound_to": "file|listing",
                       "connection": "connection"},
        "credit": {"artist": "artist"},
        "contributor": {"artist": "artist"},
        "evidence": {"origin": "origin"},
        "link": {"origin": "origin", "supersedes": "link", "run": "run",
                 "cites": "link|annotation|evidence"},
        "annotation": {"origin": "origin", "supersedes": "annotation", "listener": "listener",
                       "edit": "edit", "cites": "link|annotation|evidence"},
        "collection": {"connection": "connection"},
        "member": {"collection": "collection", "subject": "artist|recording|release"},
        "span": {"source": "file|listing"},
        "history": {"listener": "listener", "connection": "connection"},
        "listen": {"history": "history", "recording": "recording", "occurrence": "occurrence",
                   "origin": "origin"},
        "listen-source": {"connection": "connection", "listing": "listing", "file": "file"},
        "ev-aggregate-count": {"recording": "recording"},
        "ev-collection-reading": {"members": "member"},
        "ev-audio-match": {"other": "file|listing"},
        "membership-value": {"reading": "evidence"},
    }
    for rule in ("artist work release_group release recording listing connection file artwork mark "
                 "evidence link annotation occurrence version revision proposal history listen "
                 "collection member track episode").split():
        identities.setdefault(rule, {})["id"] = rule
    for rule, members in identities.items():
        for member, prefix in members.items():
            amend(defs, rule, member, ref("id"), ("Id", prefix))
    if defs["revision-id"] != ((), ("Choice", (ref("id"), ref("bstr")))):
        raise ValueError("unexpected revision-id shape")
    defs["revision-id"] = ((), ("Choice", (("Id", "revision"), ("Size", 32))))
    for rule in "ev-receipt ev-refused-submission interpretation-input".split():
        amend(defs, rule, "sha256", ref("bstr"), ("Size", 32))


class Tables:
    def __init__(self, definitions, extension_pattern):
        self.defs = definitions
        self.extension_pattern = extension_pattern
        self.nodes = []
        self.edges = []
        self.memo = {}
        self.instances = {}

    def compile(self, expr, env=None, path=()):
        env = {} if env is None else env
        op, *args = expr
        if op == "Ref":
            name, actual = args
            if name in BUILTINS or name in env:
                if actual:
                    raise ValueError(f"{name} takes no arguments")
                if name in BUILTINS:
                    return self.compile((BUILTINS[name],))
                return env[name]
            if name in path or name not in self.defs:
                raise ValueError(f"recursive or undefined CDDL rule {name}")
            params, body = self.defs[name]
            if len(params) != len(set(params)) or len(params) != len(actual):
                raise ValueError(f"wrong arity in CDDL rule {name}")
            if name == "extensions":
                if body != ("Map", (("", False, ref("any")),)):
                    raise ValueError("unexpected extensions shape")
                return self.compile(("Extensions", self.extension_pattern))
            if name == "id":
                # The TypeID parser checks the MDM spelling and the prefix bound.
                if body != ("Pattern", "[a-z][a-z_]*_[0-7][0-9a-hjkmnp-tv-z]{25}"):
                    raise ValueError("unexpected CDDL id grammar")
                return self.compile(("Id", "*"))
            bound = {param: self.compile(value, env, path) for param, value in zip(params, actual)}
            instance = (name, tuple(bound.values()))
            if instance in self.instances:
                return self.instances[instance]
            if name == "opt":
                if body != ("Choice", (ref("T"), ref("nil"), ref("withheld"))) or params != ("T",):
                    raise ValueError("unexpected opt shape")
                rule = self.compile(("Opt", ("Index", bound["T"]), ref("withheld")))
            else:
                rule = self.compile(body, bound, (*path, name))
            self.instances[instance] = rule
            return rule
        if op == "Index":
            return args[0]
        child = lambda node: self.compile(node, env, path)
        first = count = low = high = 0
        label = ""
        if op in {"Choice", "Tuple", "Map"}:
            fields = args[0] if op == "Map" else [(None, False, node) for node in args[0]]
            entries = [(child(node), key, required) for key, required, node in fields]
            first, count = len(self.edges), len(entries)
            self.edges.extend(entries)
        elif op in {"Array", "Tag", "Opt"}:
            first = child(args[-1])
            if op == "Tag":
                low = args[0]
            if op == "Opt":
                count = child(args[0])
        elif op in {"Pattern", "Extensions", "Literal", "Id"}:
            label = args[0]
            if op in {"Pattern", "Extensions"}:
                re.compile(label)
        elif op == "Size":
            low = args[0]
        elif op == "Range":
            low, high = args
        elif op not in BUILTINS.values():
            raise ValueError(f"unsupported shape operation {op}")
        key = (op, first, count, low, high, label)
        if key not in self.memo:
            self.memo[key] = len(self.nodes)
            self.nodes.append(key)
        return self.memo[key]


def cpp(text):
    return json.dumps(text, ensure_ascii=True)


def semantic_tables(core, profile, services, output):
    rows = []
    for name, entries in (("kindClasses", core["kinds"]),
                          ("recordClasses", core["record_classes"]),
                          ("profileClasses", profile["kinds"])):
        rows.append(f"constexpr Classification {name}[]{{")
        rows.extend(f"    {{{cpp(key)}, {cpp(value)}}}," for key, value in entries.items())
        rows.append("};")
    rows.append("constexpr Relation relations[]{")
    for name, entry in core["relations"].items():
        rows.append("    {" + ", ".join(map(cpp, (name, entry["from"], entry["to"], entry["class"]))) + "},")
    rows.append("};\nconstexpr MemberClass memberClasses[]{")
    for category in ("private", "unclassified", "personal", "public"):
        for kind, members in core[f"{category}_members"].items():
            rows.extend(f"    {{{cpp(kind)}, {cpp(path)}, {cpp(category)}}}," for path in members)
    rows.append("};\nconstexpr MemberClass kindMembers[]{")
    for kind, members in core["kind_unclassified_members"].items():
        rows.extend(f'    {{{cpp(kind)}, {cpp(path)}, "unclassified"}},' for path in members)
    rows.append("};\nconstexpr Namespace identifierNamespaces[]{")
    for name, entry in core["identifier_namespaces"].items():
        authority = str(entry.get("authority", False)).lower()
        rows.append("    {" + ", ".join(map(cpp, (name, entry["subject"], entry["format"]))) + f", {authority}}},")
    rows.append("};\nconstexpr Vocabulary vocabulary[]{")
    for kind, fields in core["evidence_vocabulary"].items():
        for field, values in fields.items():
            rows.append("    {{{}, {}, {}}},".format(cpp(kind), cpp(field), cpp("|".join(values))))
    rows.append("};\nconstexpr Markable markableMembers[]{")
    for kind, fields in core["markable"].items():
        rows.extend(f"    {{{cpp(kind)}, {cpp(field)}}}," for field in fields)
    rows.append("};")
    service_token = re.compile(r"\A[a-z0-9]+(?:[.-][a-z0-9]+)*\Z")
    item_token = re.compile(r"\A[a-z][a-z0-9-]*\Z")
    rows.append("constexpr RegisteredService registeredServices[]{")
    item_rows = []
    for service, entry in services.items():
        if not service_token.fullmatch(service):
            raise ValueError(f"invalid advisory service token {service!r}")
        rows.append(f"    {{{cpp(service)}, {cpp(entry['name'])}}},")
        for item, spec in entry["items"].items():
            if not item_token.fullmatch(item):
                raise ValueError(f"invalid advisory service item {service}/{item}")
            pattern = spec.get("key", "")
            if pattern:
                re.compile(pattern)
                anchored = f"\\A(?:{pattern})\\z"
                key_format = ""
            else:
                namespace = core["identifier_namespaces"].get(f"{service}-{item}")
                anchored = ""
                key_format = namespace["format"] if namespace else ""
            item_rows.append(
                "    {" + ", ".join(map(cpp, (service, item, spec["subject"], pattern, anchored, key_format))) + "},"
            )
    rows.append("};\nconstexpr RegisteredServiceItem registeredServiceItems[]{")
    rows.extend(item_rows)
    rows.append("};")
    output.write_text("\n".join(rows) + "\n")


def generate(archive, output, semantics):
    with tarfile.open(archive, "r:gz") as source:
        definitions = {}
        for path in CDDL:
            for rule, definition in Cddl(source.extractfile(path).read().decode()).definitions():
                if rule in definitions or rule in BUILTINS:
                    raise ValueError(f"duplicate CDDL definition {rule}")
                definitions[rule] = definition
        core = json.load(source.extractfile("schema/registry.json"))
        profile = json.load(source.extractfile("profiles/org.muzaiten/profile.json"))
        services = json.load(source.extractfile("registry/services.json"))
    if (core["wire"], core["mdm"], core["draft"]) != (1, 1, 6):
        raise ValueError("unsupported carrier registry")
    if (profile["name"], profile["version"]) != ("org.muzaiten", 1):
        raise ValueError("unsupported application profile")
    if {rule for rule, (params, _) in definitions.items() if params} != {"opt"}:
        raise ValueError("unsupported generic definition")
    refine_carriers(definitions)
    tables = Tables(definitions, core["lexical_grammars"]["extension"])
    for rule, (params, _) in definitions.items():
        if not params:
            tables.compile(ref(rule))
    roots = {rule: tables.compile(ref(rule)) for rule in ROOTS}
    shapes = []
    for registry, selected in ((core, False), (profile, True)):
        for kind in ("evidence", "annotation"):
            for name, entry in registry[f"{kind}_shapes"].items():
                if set(entry) - {"rule", "subject", "diagnostic"}:
                    raise ValueError(f"unsupported registered shape {name}")
                diagnostic = entry.get("diagnostic", "PROFILE-SHAPE" if selected else "EVIDENCE-SHAPE")
                shapes.append((kind, name, entry["subject"], tables.compile(ref(entry["rule"])),
                               registry["kinds"][name] if selected else "", diagnostic))
    for name, subject, value, diagnostic in (
        ("rating/1", "recording|release_group|release", ("Range", 0, 100), "RATING-RANGE"),
        ("excluded/1", "listen", ref("excluded-value"), "EXCLUDED-STATE"),
        ("membership/1", "member", ref("membership-value"), "MEMBERSHIP-STATE"),
    ):
        shapes.append(("annotation", name, subject, tables.compile(value), "", diagnostic))
    text = ["// Generated from the pinned music-data contract."]
    text.append("constexpr Node nodes[]{")
    for op, first, count, low, high, label in tables.nodes:
        text.append(f"    {{Op::{op}, {first}, {count}, {low}ULL, {high}ULL, {cpp(label)}}},")
    text.append("};\nconstexpr Edge edges[]{")
    for node, key, required in tables.edges:
        text.append(f"    {{{node}, {cpp(key or '')}, {str(required).lower()}}},")
    text.append("};")
    for name, index in roots.items():
        text.append(f"constexpr Rule rule_{name.replace('-', '_')} = {index};")
    text.append("constexpr Shape shapes[]{")
    for kind, name, subject, node, classification, diagnostic in shapes:
        text.append(f"    {{{cpp(kind)}, {cpp(name)}, {cpp(subject)}, {node}, "
                    f"{cpp(classification)}, {cpp(diagnostic)}}},")
    text.append("};\nconstexpr std::string_view referenceRelations[]{")
    text.extend(f"    {cpp(name)}," for name in core["relations"] if name != "identified-by")
    text.append("};")
    text.append(f"constexpr auto kindPattern = {cpp(core['lexical_grammars']['kind'])};")
    output.write_text("\n".join(text) + "\n")
    semantic_tables(core, profile, services, semantics)


if __name__ == "__main__":
    generate(*(Path(arg) for arg in sys.argv[1:]))
