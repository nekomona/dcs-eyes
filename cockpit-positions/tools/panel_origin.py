"""Read explicit cockpit model origins from the reviewed aircraft panel layouts."""

import math
from pathlib import Path

from luaparser import ast, astnodes as lua


# These seats share the main panel's model frame. The UH-60L rear seats use
# absolute seat definitions in Views.lua.
PANEL_SEATS = {"UH-60L": {1, 2}, "TF-51D": {1}, "MiG-21Bis": {1}}
PANEL_GLOBALS = ("cockpit_local_point", "shape_name", "shape")
TF_51D_MODEL = ("cockpit", "shape", "cockpit_tf-51d.edm")


def _names(nodes):
    return {node.id for node in nodes if isinstance(node, lua.Name)}


def _table_key(node):
    if node.notation == lua.IndexNotation.DOT:
        return node.idx.id
    if isinstance(node.idx, lua.String):
        return node.idx.s.decode("utf-8", errors="replace")
    return None


def _written_globals(target, locals_):
    if isinstance(target, lua.Name):
        if target.id not in locals_:
            yield target.id
    elif isinstance(target, lua.Index):
        if isinstance(target.value, lua.Name) and target.value.id in {"_G", "_ENV"} - locals_:
            key = _table_key(target)
            yield from (PANEL_GLOBALS if key is None else (key,))
        else:
            # A modification to an origin's table also invalidates the literal.
            yield from _written_globals(target.value, locals_)


def _panel_assignments(block):
    """Find unique top-level global definitions and detect conflicting writes."""
    writes = {name: [] for name in PANEL_GLOBALS}

    def record(target, value, locals_):
        for name in _written_globals(target, locals_):
            if name in writes:
                writes[name].append(value if isinstance(target, lua.Name) else None)

    def visit(node, locals_, top_level=False):
        # Return whether control flow can skip a later statement in the chunk.
        if isinstance(node, lua.Block):
            scope = locals_.copy()
            may_skip = False
            for statement in node.body:
                may_skip |= visit(statement, scope, top_level and not may_skip)
                if isinstance(statement, lua.LocalAssign):
                    scope.update(_names(statement.targets))
                elif isinstance(statement, lua.LocalFunction):
                    scope.update(_names([statement.name]))
            return may_skip
        if isinstance(node, lua.Assign) and not isinstance(node, lua.LocalAssign):
            for index, target in enumerate(node.targets):
                value = node.values[index] if top_level and index < len(node.values) and "_ENV" not in locals_ else None
                if isinstance(value, lua.Name) and value.id in locals_:
                    value = None
                record(target, value, locals_)
        if isinstance(node, (lua.Function, lua.LocalFunction, lua.AnonymousFunction, lua.Method)):
            if isinstance(node, lua.Function):
                record(node.name, None, locals_)
            scope = locals_ | _names(node.args)
            if isinstance(node, lua.LocalFunction):
                scope.add(node.name.id)
            visit(node.body, scope)
            return False
        if isinstance(node, (lua.Fornum, lua.Forin)):
            targets = [node.target] if isinstance(node, lua.Fornum) else node.targets
            header = (node.start, node.stop, node.step) if isinstance(node, lua.Fornum) else node.iter
            for expression in header:
                visit(expression, locals_)
            return visit(node.body, locals_ | _names(targets))
        if isinstance(node, lua.Call) and _names([node.func]) == {"rawset"} and "rawset" not in locals_:
            if len(node.args) == 3 and _names(node.args[:1]) & ({"_G", "_ENV"} - locals_):
                record(lua.Index(node.args[1], node.args[0], lua.IndexNotation.SQUARE), None, locals_)
        if isinstance(node, (lua.Return, lua.Goto)):
            return True
        if isinstance(node, lua.Node):
            return visit(list(vars(node).values()), locals_)
        if isinstance(node, list):
            may_skip = False
            for child in node:
                may_skip |= visit(child, locals_)
            return may_skip
        return False

    visit(block, set(), top_level=True)
    return writes


def _literal_point(node):
    if not isinstance(node, lua.Table) or len(node.fields) != 3:
        return None
    point = []
    for field in node.fields:
        value = field.value
        negative = isinstance(value, lua.UMinusOp)
        if negative:
            value = value.operand
        if field.key is not None or not isinstance(value, lua.Number) or not math.isfinite(value.n):
            return None
        point.append(-value.n if negative else value.n)
    return point


def panel_origin(folder, unit_type, controls_script, find_models):
    """Return (selected EDM, origin) when the panel can be tied to the model."""
    if unit_type not in PANEL_SEATS or not controls_script:
        return None, None
    root = Path(folder).resolve()
    # The MiG places the clickable and main panel scripts directly under Cockpit.
    # Require the reviewed layout rather than accepting an unrelated panel elsewhere.
    scripts = root / "Cockpit"
    if unit_type != "MiG-21Bis":
        scripts = scripts / "Scripts"
    if Path(controls_script).resolve() != (scripts / "clickabledata.lua").resolve():
        return None, None
    try:
        panel = (scripts / "mainpanel_init.lua").read_text(encoding="utf-8-sig")
        writes = _panel_assignments(ast.parse(panel).body)
        origin = writes["cockpit_local_point"]
        point = _literal_point(origin[0]) if len(origin) == 1 else None
    except (OSError, UnicodeError, ValueError, OverflowError, RecursionError, ast.SyntaxException):
        return None, None
    if point is None or len(writes["shape_name"]) != 1:
        return None, None

    shape_name, = writes["shape_name"]
    if isinstance(shape_name, lua.String):
        models = find_models(folder, shape_name.s.decode("utf-8", errors="replace") + ".edm")
    elif unit_type == "TF-51D" and isinstance(shape_name, lua.Name) and shape_name.id == "shape":
        shape = writes["shape"]
        if shape and (len(shape) != 1 or not isinstance(shape[0], lua.String) or
                      shape[0].s.lower() + b".edm" != TF_51D_MODEL[-1].encode("ascii")):
            return None, None
        # Stock TF-51D obtains the shape from a separate script.
        models = find_models(folder, TF_51D_MODEL[-1])
        if len(models) == 1:
            model_parts = Path(models[0]).resolve().parts
            if tuple(part.casefold() for part in model_parts[-3:]) != TF_51D_MODEL:
                return None, None
    else:
        return None, None
    if len(models) != 1:
        return None, None
    model = Path(models[0]).resolve()
    if root not in model.parents:
        return None, None
    return models[0], point
