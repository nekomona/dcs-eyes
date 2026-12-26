"""Reader for DCS World .edm model files (file format version 10).

It reads as much of a file as is needed to return the named connectors of a model with their
position in model coordinates: header, root node, transformation nodes (with their animation by
draw arguments), and the CONNECTORS list. The geometry (render nodes) is not read.

The layout follows the reverse-engineered "EDM Specification" of the Blender_ioEDM project
(ndevenish/Blender_ioEDM, MIT licence), with the differences found in the class version 3 files
that current DCS versions ship: vectors and quaternions of animation nodes are doubles, and the
two type indexes after the lookup table are empty. How the parts of an animation node combine is
not written down anywhere; the order used here (see Animation.local_matrix) was found by testing
the candidates against the meshes of the cockpit models of the F/A-18C, F-16C, JF-17, Su-25T and
TF-51D: with this order every bat, lever and needle stands square to the axis it turns about.
Anything unknown stops the reader with an error that names the place.
"""
import math
import struct


class EdmError(Exception):
    pass


def _identity():
    return (1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0)


def _multiply(a, b):
    """a * b for 4x4 matrices stored column-major (osg::Matrixd), as in the file."""
    result = [0.0] * 16
    for column in range(4):
        for row in range(4):
            result[column * 4 + row] = sum(a[k * 4 + row] * b[column * 4 + k] for k in range(4))
    return tuple(result)


def _translation(offset):
    matrix = list(_identity())
    matrix[12:15] = offset
    return tuple(matrix)


def _rotation(q):
    """A unit quaternion (x, y, z, w), as osg stores it, as a rotation matrix."""
    x, y, z, w = q
    norm = math.sqrt(x * x + y * y + z * z + w * w) or 1.0
    x, y, z, w = x / norm, y / norm, z / norm, w / norm
    return (1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y), 0.0,
            2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x), 0.0,
            2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y), 0.0,
            0.0, 0.0, 0.0, 1.0)


def _scaling(factors):
    matrix = list(_identity())
    matrix[0], matrix[5], matrix[10] = factors
    return tuple(matrix)


def _lengths(matrix):
    """The length of the x, y and z axis of a transform: the scale it applies."""
    return tuple(math.sqrt(sum(matrix[axis * 4 + row] ** 2 for row in range(3))) for axis in range(3))


def _blend(before, after, frame):
    """The value between two key frames: linear for vectors, along the arc for quaternions."""
    t = (frame - before[0]) / (after[0] - before[0])
    if len(before[1]) == 4:
        a, b = before[1], after[1]
        dot = sum(x * y for x, y in zip(a, b))
        if dot < 0:                        # the other way round the sphere is the short arc
            b = tuple(-v for v in b)
            dot = -dot
        if dot > 0.9995:                   # nearly the same rotation: linear is exact enough
            blended = [x + (y - x) * t for x, y in zip(a, b)]
        else:
            angle = math.acos(min(dot, 1.0))
            s = math.sin(angle)
            blended = [(math.sin((1 - t) * angle) * x + math.sin(t * angle) * y) / s for x, y in zip(a, b)]
        norm = math.sqrt(sum(v * v for v in blended))
        return tuple(v / norm for v in blended)
    return tuple(x + (y - x) * t for x, y in zip(before[1], after[1]))


def _key_value(keys, frame):
    """The value of key frames at a frame; outside the range of the keys the nearest key."""
    if frame <= keys[0][0]:
        return keys[0][1]
    if frame >= keys[-1][0]:
        return keys[-1][1]
    for before, after in zip(keys, keys[1:]):
        if before[0] <= frame <= after[0]:
            return before[1] if before[0] == after[0] else _blend(before, after, frame)
    return keys[0][1]


class Animation:
    """What moves a node: a base transform, and key frames of draw arguments.

    The file gives the base as a matrix, a pivot point, two quaternions and a scale. They apply
    as: the node matrix, the translation of the pivot, the key translations, the first quaternion
    (tf_Quat1), the animated rotation and the scale. The second quaternion (tf_Quat2) is read but
    not applied: with it, the switches of the F-16C and about half of the moving parts of the
    other cockpits stand tilted by up to 44 degrees; without it they all stand square to the
    axis they turn about. The key translations lie in the frame of the pivot, before all
    rotations."""

    def __init__(self, reader=None):
        if reader is not None:
            self._read_transform(reader)
        else:                              # a node that only switches the visibility
            self.matrix, self.pivot, self.scale = _identity(), (0.0, 0.0, 0.0), (1.0, 1.0, 1.0)
            self.base_rotation, self.second_quaternion = (0.0, 0.0, 0.0, 1.0), (0.0, 0.0, 0.0, 1.0)
        self.channels = []                  # (kind, argument, keys) with keys [(frame, value)]

    def _read_transform(self, reader):
        self.matrix = reader.f64x(16)       # tf_Matrix
        self.pivot = reader.f64x(3)         # tf_Position, in the frame of the parent node
        self.base_rotation = reader.f64x(4)     # tf_Quat1: the frame the keys act in
        self.second_quaternion = reader.f64x(4)  # tf_Quat2: kept from the file, not applied
        self.scale = reader.f64x(3)         # tf_Scale

    def _read_channels(self, reader):
        for kind in ("position", "rotation"):
            for _ in range(reader.u32()):
                argument = reader.u32()
                width = 3 if kind == "position" else 4
                self.channels.append((kind, argument,
                                      [(reader.f64x(1)[0], reader.f64x(width)) for _ in range(reader.u32())]))
        for _ in range(reader.u32()):       # scale keys come in two lists of unknown relation
            argument = reader.u32()
            first = [(reader.f64x(1)[0], reader.f64x(4)) for _ in range(reader.u32())]
            second = [(reader.f64x(1)[0], reader.f64x(3)) for _ in range(reader.u32())]
            self.channels.append(("scale", argument, second or [(f, v[:3]) for f, v in first]))

    @classmethod
    def animated(cls, reader):
        self = cls(reader)
        self._read_channels(reader)
        return self

    @classmethod
    def visibility(cls, reader):
        """model::ArgVisibilityNode: no transform, only for each draw argument the value
        ranges in which the node is shown."""
        self = cls()
        for _ in range(reader.u32()):
            argument = reader.u32()
            ranges = []
            for _ in range(reader.u32()):
                low, high = reader.f64x(2)
                ranges.append((low if abs(low) < 1e30 else math.copysign(math.inf, low),
                               high if abs(high) < 1e30 else math.copysign(math.inf, high)))
            self.channels.append(("visibility", argument, ranges))
        return self

    def arguments(self, kinds=("position", "rotation", "scale")):
        return sorted({argument for kind, argument, _keys in self.channels if kind in kinds})

    def key_frames(self, argument):
        return sorted({frame for kind, arg, keys in self.channels
                       if arg == argument and kind != "visibility" for frame, _value in keys})

    def visible_ranges(self):
        """[(argument, low, high)]: the node is shown while the argument lies in low..high;
        the ends are infinite when the file has none (it writes 1e300 there)."""
        return [(argument, low, high) for kind, argument, ranges in self.channels if kind == "visibility"
                for low, high in ranges]

    def local_matrix(self, values=None):
        """The transform of the node, relative to its parent, for draw argument values given as
        {argument: value}. An argument that is not given takes its key frame nearest to 0."""
        values = values or {}
        matrix = _multiply(self.matrix, _translation(self.pivot))
        for kind, argument, keys in self.channels:
            if kind == "position":
                matrix = _multiply(matrix, _translation(_key_value(keys, values.get(argument, 0.0))))
        matrix = _multiply(matrix, _rotation(self.base_rotation))
        for kind, argument, keys in self.channels:
            if kind == "rotation":
                matrix = _multiply(matrix, _rotation(_key_value(keys, values.get(argument, 0.0))))
        for kind, argument, keys in self.channels:
            if kind == "scale":
                matrix = _multiply(matrix, _scaling(_key_value(keys, values.get(argument, 0.0))))
        return _multiply(matrix, _scaling(self.scale))


class Node:
    """A node of the transformation tree. `matrix` is the node's own transform, relative to
    its parent; `parent` the index of the parent node, -1 for none; `animation` the Animation
    of the node, or None for a node that does not move."""

    def __init__(self, kind, name, matrix, animation=None):
        self.kind = kind
        self.name = name
        self.matrix = matrix
        self.animation = animation
        self.parent = -1

    def local_matrix(self, values=None):
        return self.matrix if self.animation is None else self.animation.local_matrix(values)


class Connector:
    """A named point of the model, as the cockpit scripts refer to it. `node` is the
    transformation node it is attached to. The other fields are filled in by read_model, for
    the draw argument values it was asked for."""

    def __init__(self, name, node):
        self.name = name
        self.node = node        # index into Model.nodes
        self.position = (0.0, 0.0, 0.0)   # model coordinates, metres
        self.box = (0.0, 0.0, 0.0)        # half size of the oriented hit box, metres; 1.0 = none
        self.arguments = ()               # draw arguments that move a node of the chain
        self.visibility = ()              # (argument, low, high): shown while argument is in low..high
        self.chain = ()                   # the node and its ancestors, nearest first


class Model:
    def __init__(self, nodes, connectors, bounding_box):
        self.nodes = nodes
        self.connectors = connectors
        self.bounding_box = bounding_box

    def matrix(self, index, values=None):
        """The transform of a node in model coordinates for draw argument values
        ({argument: value}); arguments that are not given take their key frame nearest to 0."""
        world = _identity()
        while index >= 0:
            world = _multiply(self.nodes[index].local_matrix(values), world)
            index = self.nodes[index].parent
        return world

    def position(self, index, values=None):
        """The origin of a node in model coordinates, in metres."""
        return self.matrix(index, values)[12:15]

    def key_frames(self, index, argument):
        """The frames at which a draw argument has keys in a node and its ancestors."""
        frames = set()
        while index >= 0:
            animation = self.nodes[index].animation
            if animation is not None:
                frames.update(animation.key_frames(argument))
            index = self.nodes[index].parent
        return sorted(frames)


class _Reader:
    def __init__(self, data):
        self.data = data
        self.pos = 0
        self.lookup = []

    def take(self, count):
        end = self.pos + count
        if end > len(self.data):
            raise EdmError("file ends at %d, %d more bytes needed" % (len(self.data), end - len(self.data)))
        chunk = self.data[self.pos:end]
        self.pos = end
        return chunk

    def unpack(self, fmt):
        return struct.unpack("<" + fmt, self.take(struct.calcsize("<" + fmt)))

    def u8(self):
        return self.unpack("B")[0]

    def u16(self):
        return self.unpack("H")[0]

    def u32(self):
        return self.unpack("I")[0]

    def i32(self):
        return self.unpack("i")[0]

    def f32x(self, count):
        return self.unpack("%df" % count)

    def f64x(self, count):
        return self.unpack("%dd" % count)

    def text(self):
        """A string of the lookup table, referred to by its index."""
        index = self.u32()
        if index >= len(self.lookup):
            raise EdmError("string index %d is outside the lookup table (%d entries) at byte %d"
                           % (index, len(self.lookup), self.pos - 4))
        return self.lookup[index]

    def uint_string(self):
        return self.take(self.u32()).decode("cp1251")


_PROPERTY_VALUES = {
    "model::Property<unsigned int>": lambda r: r.u32(),
    "model::Property<int>": lambda r: r.i32(),
    "model::Property<float>": lambda r: r.unpack("f")[0],
    "model::Property<osg::Vec2f>": lambda r: r.f32x(2),
    "model::Property<osg::Vec3f>": lambda r: r.f32x(3),
    "model::Property<osg::Vec4f>": lambda r: r.f32x(4),
}

_ANIMATED_VALUES = {
    "model::AnimatedProperty<float>": 1,
    "model::AnimatedProperty<osg::Vec2f>": 2,
    "model::AnimatedProperty<osg::Vec3f>": 3,
}


def _property_set(reader):
    """model::PropertiesSet: a list of named properties."""
    result = {}
    for _ in range(reader.u32()):
        kind = reader.text()
        name = reader.text()
        if kind in _PROPERTY_VALUES:
            result[name] = _PROPERTY_VALUES[kind](reader)
        elif kind in _ANIMATED_VALUES:
            size = _ANIMATED_VALUES[kind]
            argument = reader.u32()
            keys = [(reader.f64x(1)[0], reader.f32x(size)) for _ in range(reader.u32())]
            result[name] = {"argument": argument, "keys": keys}
        elif kind == "model::ArgumentProperty":
            result[name] = {"argument": reader.u32()}
        else:
            raise EdmError("unknown property type %r (%r) at byte %d" % (kind, name, reader.pos))
    return result


def _material(reader):
    """A material: a list of key/value pairs where the key tells the type of the value."""
    for _ in range(reader.u32()):
        key = reader.text()
        # The F-14 cockpit models store DECAL as one byte, before the next material.
        if key in ("BLENDING", "CULLING", "SHADOWS", "DECAL"):
            reader.u8()
        elif key in ("DEPTH_BIAS", "FLAGS"):
            reader.u32()
        elif key in ("MATERIAL_NAME", "NAME"):
            reader.text()
        elif key == "TEXTURES":
            for _ in range(reader.u32()):
                reader.i32()
                reader.i32()
                reader.text()
                reader.unpack("4I")
                reader.f32x(16)
        elif key == "TEXTURE_COORDINATES_CHANNELS":
            reader.take(4 * reader.u32())
        elif key == "VERTEX_FORMAT":
            reader.take(reader.u32())
        elif key in ("UNIFORMS", "ANIMATED_UNIFORMS"):
            _property_set(reader)
        else:
            raise EdmError("unknown material entry %r at byte %d" % (key, reader.pos - 4))


def _node(reader):
    """model::Node and its derivatives, as they appear in the list of transformation nodes."""
    kind = reader.text()
    name = reader.uint_string()
    reader.u32()                    # class version; 0 in all files seen
    _property_set(reader)
    matrix = _identity()
    animation = None

    if kind == "model::Node":
        pass
    elif kind == "model::TransformNode":
        matrix = reader.f64x(16)
    elif kind in ("model::ArgRotationNode", "model::ArgPositionNode", "model::ArgScaleNode",
                  "model::ArgAnimationNode"):
        animation = Animation.animated(reader)
    elif kind == "model::ArgAnimatedBone":
        animation = Animation.animated(reader)
        # The bone adds a matrix (xf_Bone) after the animation; where it belongs to the bones
        # it binds is not known, so it is not applied to the node.
        reader.f64x(16)
    elif kind == "model::ArgVisibilityNode":
        animation = Animation.visibility(reader)
    elif kind == "model::LodNode":
        reader.take(16 * reader.u32())
    elif kind == "model::Bone":
        reader.f64x(32)
    else:
        raise EdmError("unknown node type %r (%r) at byte %d" % (kind, name, reader.pos))
    return Node(kind, name, matrix, animation)


def read_model(path):
    """The transformation nodes and the named connectors of a model file. The position of a
    connector is in model coordinates, in metres, for the draw argument values nearest to 0
    (other poses: Model.position). Cockpit models use the axes of the aircraft: x forwards,
    y up, z to the right (the eye points in the Views.lua of the modules are given in the same
    axes)."""
    with open(path, "rb") as file:
        data = file.read()
    reader = _Reader(data)

    if data[:3] != b"EDM":
        raise EdmError("not an EDM file")
    reader.pos = 3
    version = reader.u16()
    if version != 10:
        raise EdmError("file format version %d is not supported (only 10)" % version)
    # The lookup table: null separated strings, referred to by their index.
    reader.lookup = [text.decode("cp1251") for text in reader.take(reader.u32()).split(b"\0")]

    # Two indexes of type counts; empty in the current files.
    reader.take(4 * reader.u32())
    reader.take(4 * reader.u32())

    # The root node.
    if reader.text() != "model::RootNode":
        raise EdmError("the root node is missing at byte %d" % (reader.pos - 4))
    reader.uint_string()
    reader.u32()
    if _property_set(reader).get("__VERSION__", 0) < 3:
        reader.u8()                # one byte more in the older class version
    bounding_box = (reader.f64x(3), reader.f64x(3))
    reader.f64x(12)                # four more vectors
    for _ in range(reader.u32()):
        _material(reader)
    reader.take(8)                 # two unknown integers

    # The transformation nodes, then the parent of each one.
    nodes = [_node(reader) for _ in range(reader.u32())]
    for node in nodes:
        node.parent = reader.i32()

    # The render items; only the connectors are read.
    connectors = []
    for _ in range(reader.u32()):
        key = reader.text()
        if key != "CONNECTORS":
            raise EdmError("the list %r comes before CONNECTORS at byte %d" % (key, reader.pos - 4))
        for _ in range(reader.u32()):
            if reader.text() != "model::Connector":
                raise EdmError("expected a connector at byte %d" % (reader.pos - 4))
            name = reader.uint_string()
            # Two unknown integers, the parent node, and another unknown one; zero except for
            # the parent in all files seen.
            _, _, parent, _ = reader.unpack("3Ii")
            if not -1 <= parent < len(nodes):
                raise EdmError("connector %r refers to node %d of %d" % (name, parent, len(nodes)))
            connectors.append(Connector(name, parent))
        break

    # The transform of every node in model coordinates: its own matrix behind those of its
    # ancestors. (The lists after CONNECTORS are not read.)
    world = [None] * len(nodes)

    def world_matrix(index):
        if index < 0:
            return _identity()
        if world[index] is None:
            world[index] = _multiply(world_matrix(nodes[index].parent), nodes[index].local_matrix())
        return world[index]

    for connector in connectors:
        matrix = world_matrix(connector.node)
        connector.position = matrix[12:15]
        connector.box = _lengths(matrix)
        index = connector.node
        while index >= 0:
            connector.chain += (index,)
            animation = nodes[index].animation
            if animation is not None:
                connector.arguments += tuple(animation.arguments())
                connector.visibility += tuple(animation.visible_ranges())
            index = nodes[index].parent
            if len(connector.chain) > len(nodes):
                raise EdmError("loop in the parents of connector %r" % connector.name)
    return Model(nodes, connectors, bounding_box)
