# BlendSceneExport.py - reads a whole .blend scene for the editor's scene import (SourceScene.hpp).
#
# Run by Editor/Source/Editor/Import/Blend/BlendSceneReader.cpp through BlenderProcess:
#   blender --background --factory-startup --disable-autoexec <file.blend> --python-exit-code 1
#           --python BlendSceneExport.py -- <bucket folder> <texture extension> <texture extension> ...
# The extensions are the engine's texture source formats (TextureSourceFormats.hpp), dot and lower case.
#
# What it reads is what Cycles renders: the RENDER depsgraph of the active view layer at the file's saved frame,
# taken inside a RenderEngine of its own (a render depsgraph exists only inside a render). Every unique evaluated
# mesh is written once with all the world matrices it is placed at; nothing is realized.
#
# Everything written is in the engine's units and axes: centimetres, Y up, -Z forward. A Blender point (x, y, z)
# in metres is (100 x, 100 z, -100 y); a matrix M becomes C M C^-1 with C that change of basis.
#
# Output in the bucket folder:
#   manifest.json        - format version, census, meshes, materials, suns, sky, cameras, player start, notes
#   meshes/<n>.bin       - per unique mesh: every submesh's vertices (float32 position 3, normal 3, uv 2), then
#                          every submesh's triangles (uint32 x 3, relative to the submesh's first vertex)
#   placements.bin       - float32 4x4 column-major world matrices, the meshes' placements in manifest order
#   textures/<name>.png  - images the engine does not read as they are (.psd, packed), re-encoded
#   sky.hdr              - the panorama the camera sees, its sun lobe cut out, radiance in cd/m2
# A source the reader cannot read faithfully is refused: refusal.txt holds the reason and Blender exits non-zero.

import bpy
import json
import math
import os
import sys

import numpy as np
from mathutils import Vector

FORMAT_VERSION = 2

# The engine's basis change: engine = P * blender (x, z, -y), lengths times 100 (metres -> centimetres).
AXES = np.array( [ [ 1.0, 0.0, 0.0 ], [ 0.0, 0.0, 1.0 ], [ 0.0, -1.0, 0.0 ] ] )
# Centimetres per Blender unit: 100 x the scene's unit scale (0.01 for a file authored in centimetres); export()
# sets it from scene.unit_settings.scale_length before anything is converted.
CM_PER_UNIT = 100.0

# Photometric: 683 lm/W turns Blender's W/m2 and W/m2/sr into lux and cd/m2.
LUMENS_PER_WATT = 683.0
LUMINANCE = np.array( [ 0.2126, 0.7152, 0.0722 ] )

PANORAMA_WIDTH = 4096
PANORAMA_HEIGHT = 2048
PANORAMA_SAMPLES = 16
# A sun lobe is the connected region around the brightest pixel above this share of it; it is a sun only when the
# region stays inside LOBE_WINDOW_DEGREES of its peak (a compact source, not a bright overcast sky).
LOBE_THRESHOLD = 0.01
LOBE_WINDOW_DEGREES = 20.0

# Shadow rays past ground the player cannot stand on (foliage cards, alpha-masked leaves).
PLAYER_START_RECASTS = 64

# Nodes the texture trace walks through, each with the inputs that carry the signal, preferred first (a Hue
# Saturation node carries its Color, never its Hue). The node's own effect is lost; its other inputs are noted with
# their values.
PASS_THROUGH_NODES = {
    'HUE_SAT': ( 'Color', ), 'BRIGHTCONTRAST': ( 'Color', ), 'GAMMA': ( 'Color', ), 'INVERT': ( 'Color', ),
    'CURVE_RGB': ( 'Color', ), 'RGBTOBW': ( 'Color', ), 'CURVE_FLOAT': ( 'Value', ), 'VALTORGB': ( 'Fac', ),
    'MIX': ( 'A', 'B' ), 'MIX_RGB': ( 'Color1', 'Color2' ), 'MATH': ( 'Value', ), 'CLAMP': ( 'Value', ),
    'MAP_RANGE': ( 'Value', 'Vector' ), 'VECT_MATH': ( 'Vector', ),
}


class Refusal( Exception ):
    pass


def engine_vector( v ):
    return AXES @ np.asarray( v, dtype=np.float64 )


def engine_point( v ):
    return CM_PER_UNIT * engine_vector( v )


def unit( v ):
    n = np.linalg.norm( v )
    return v / n if n > 0.0 else v


class Notes:
    def __init__( self ):
        self.excluded = []
        self.approximated = []
        self._seen = set()

    def exclude( self, subject, reason ):
        self._add( self.excluded, subject, reason )

    def approximate( self, subject, reason ):
        self._add( self.approximated, subject, reason )

    def _add( self, rows, subject, reason ):
        key = ( id( rows ), subject, reason )
        if key not in self._seen:
            self._seen.add( key )
            rows.append( { 'Subject': subject, 'Reason': reason } )


# --- node graph --------------------------------------------------------------------------------------------------

def socket_by_identifier( sockets, identifier ):
    for s in sockets:
        if s.identifier == identifier:
            return s
    raise Refusal( 'socket {} is missing'.format( identifier ) )


def active_group_output( tree ):
    outputs = [ n for n in tree.nodes if n.type == 'GROUP_OUTPUT' ]
    for n in outputs:
        if n.is_active_output:
            return n
    if outputs:
        return outputs[ 0 ]
    raise Refusal( 'node group {} has no Group Output'.format( tree.name ) )


def source_of( sock, stack ):
    """The output socket feeding input `sock`, through reroutes, muted nodes and group boundaries.

    Returns (output socket, stack) or (None, the input socket whose default value stands, its stack)."""
    while True:
        links = [ l for l in sock.links if l.is_valid and not l.is_muted ]
        if not links:
            return None, sock, stack
        out = links[ 0 ].from_socket
        node = out.node
        if node.type == 'REROUTE':
            sock = node.inputs[ 0 ]
            continue
        if node.mute:
            through = [ il.from_socket for il in node.internal_links if il.to_socket == out ]
            if not through:
                raise Refusal( 'muted node {} passes nothing to {}'.format( node.name, out.name ) )
            sock = through[ 0 ]
            continue
        if node.type == 'GROUP':
            if node.node_tree is None:
                raise Refusal( 'group node {} has no node group'.format( node.name ) )
            sock = socket_by_identifier( active_group_output( node.node_tree ).inputs, out.identifier )
            stack = stack + [ node ]
            continue
        if node.type == 'GROUP_INPUT':
            if not stack:
                raise Refusal( 'Group Input {} outside a group'.format( node.name ) )
            sock = socket_by_identifier( stack[ -1 ].inputs, out.identifier )
            stack = stack[ :-1 ]
            continue
        return out, stack


def resolve( sock, stack ):
    found = source_of( sock, stack )
    if len( found ) == 3:
        return None, found[ 1 ], found[ 2 ]
    return found[ 0 ], None, found[ 1 ]


def default_of( sock ):
    v = sock.default_value
    if isinstance( v, float ) or isinstance( v, int ) or isinstance( v, bool ):
        return [ float( v ), 0.0, 0.0, 0.0 ]
    values = [ float( x ) for x in v ]
    return ( values + [ 0.0, 0.0, 0.0, 0.0 ] )[ :4 ]


def constant_of( sock, stack ):
    """The value of an input fed by nothing, a Value or an RGB node; None when it varies over the surface."""
    out, end, stack = resolve( sock, stack )
    if out is None:
        return default_of( end )
    if out.node.type in ( 'VALUE', 'RGB' ):
        return default_of( out )
    return None


def value_text( sock, value ):
    """An input's value as a note states it: a number, a tuple, or 'varying' when something non-constant feeds it."""
    if value is None:
        return 'varying'
    if sock.type in ( 'VALUE', 'INT', 'BOOLEAN' ):
        return '{:g}'.format( value[ 0 ] )
    return '({})'.format( ', '.join( '{:g}'.format( v ) for v in value[ :len( sock.default_value ) ] ) )


def input_named( node, name ):
    s = node.inputs.get( name )
    if s is None:
        raise Refusal( 'node {} ({}) has no input {}'.format( node.name, node.type, name ) )
    return s


# --- textures ----------------------------------------------------------------------------------------------------

class Textures:
    def __init__( self, bucket, extensions, notes ):
        self.bucket = bucket
        self.extensions = extensions
        self.notes = notes
        self.by_image = {}
        self.sources = []
        self.missing = []
        self.png_names = set()

    def path_of( self, image ):
        """The path the manifest names for `image`: the file itself, or a PNG re-encoded into the bucket."""
        key = image.as_pointer()
        if key in self.by_image:
            return self.by_image[ key ]
        if image.source != 'FILE':
            raise Refusal( 'image {} is a {} image; only single files are read'.format( image.name, image.source ) )
        source = None
        if image.packed_file is None:
            source = os.path.normpath( bpy.path.abspath( image.filepath, library=image.library ) )
            if not os.path.isfile( source ):
                self.missing.append( '{} ({})'.format( image.name, source ) )
                self.by_image[ key ] = None
                return None
            self.sources.append( source )
        extension = os.path.splitext( source )[ 1 ].lower() if source else ''
        if source and extension in self.extensions:
            path = source
        else:
            path = self.reencode( image, source )
        self.by_image[ key ] = path
        return path

    def reencode( self, image, source ):
        stem = os.path.splitext( os.path.basename( source ) )[ 0 ] if source else image.name
        name = stem
        n = 2
        while name.lower() in self.png_names:
            name = '{}_{}'.format( stem, n )
            n += 1
        self.png_names.add( name.lower() )
        relative = 'textures/{}.png'.format( name )
        target = os.path.join( self.bucket, 'textures', name + '.png' )
        os.makedirs( os.path.dirname( target ), exist_ok=True )
        if image.size[ 0 ] == 0 or image.size[ 1 ] == 0:
            raise Refusal( 'image {} ({}) could not be read by Blender'.format( image.name, source ) )
        image.file_format = 'PNG'
        image.save( filepath=target, save_copy=True )
        if not os.path.isfile( target ):
            raise Refusal( 'image {} was not re-encoded to {}'.format( image.name, target ) )
        self.notes.approximate( image.name, 're-encoded to PNG ({} is not an engine source format)'.format(
            os.path.splitext( source )[ 1 ] if source else 'packed' ) )
        return relative


# --- materials ---------------------------------------------------------------------------------------------------

def sampler_of( node, subject, notes ):
    wrap = { 'REPEAT': 'repeat', 'EXTEND': 'clamp', 'MIRROR': 'mirror', 'CLIP': 'clamp' }.get( node.extension )
    if wrap is None:
        raise Refusal( '{}: image extension {} is unknown'.format( subject, node.extension ) )
    if node.extension == 'CLIP':
        notes.approximate( subject, 'image node {}: Clip read as Clamp (transparent border lost)'.format( node.name ) )
    filter_ = 'nearest' if node.interpolation == 'Closest' else 'linear'
    if wrap == 'repeat' and filter_ == 'linear':
        return None
    return { 'WrapU': wrap, 'WrapV': wrap, 'Filter': filter_ }


class MaterialReader:
    def __init__( self, textures, notes ):
        self.textures = textures
        self.notes = notes
        self.cache = {}

    def read( self, material ):
        """(entries dict, kind) with kind 'surface' or 'volume'."""
        key = material.as_pointer()
        if key not in self.cache:
            self.cache[ key ] = self._read( material )
        return self.cache[ key ]

    def _read( self, mat ):
        self.subject = mat.name
        self.entries = {}
        self.mapping = None
        tree = mat.node_tree
        if tree is None:
            raise Refusal( 'material {} has no node tree'.format( mat.name ) )
        outputs = [ n for n in tree.nodes if n.type == 'OUTPUT_MATERIAL' and n.target in ( 'ALL', 'CYCLES' ) ]
        active = [ n for n in outputs if n.is_active_output ]
        output = ( active or outputs or [ None ] )[ 0 ]
        if output is None:
            raise Refusal( 'material {} has no Material Output'.format( mat.name ) )
        surface = input_named( output, 'Surface' )
        volume = input_named( output, 'Volume' )
        if not surface.is_linked:
            if volume.is_linked:
                return {}, 'volume'
            raise Refusal( 'material {} has no surface shader'.format( mat.name ) )
        if volume.is_linked:
            self.notes.approximate( mat.name, 'volume shader not read' )

        found = { 'principled': None, 'emission': None, 'translucent': None, 'alpha': None }
        self.walk( surface, [], found )
        if found[ 'principled' ] is None and found[ 'emission' ] is None:
            raise Refusal( 'material {}: its surface has neither a Principled BSDF nor an Emission'.format( mat.name ) )

        if found[ 'principled' ] is not None:
            self.read_principled( *found[ 'principled' ] )
        if found[ 'emission' ] is not None:
            node, stack = found[ 'emission' ]
            self.read_input( input_named( node, 'Color' ), stack, 'blender.Emission' )
            self.read_scalar( input_named( node, 'Strength' ), stack, 'blender.EmissionStrength' )
        if found[ 'translucent' ] is not None:
            node, stack = found[ 'translucent' ]
            self.read_input( input_named( node, 'Color' ), stack, 'blender.SubsurfaceColor' )
            self.entries[ 'source.foliage' ] = { 'Value': [ 1.0, 0.0, 0.0, 0.0 ] }
            self.entries[ 'source.twoSided' ] = { 'Value': [ 1.0, 0.0, 0.0, 0.0 ] }
        if found[ 'alpha' ] is not None:
            self.read_alpha( *found[ 'alpha' ] )

        displacement = input_named( output, 'Displacement' )
        if displacement.is_linked:
            self.read_displacement( mat, displacement )
        if not mat.use_backface_culling:
            self.entries[ 'blender.doubleSided' ] = { 'Value': [ 1.0, 0.0, 0.0, 0.0 ] }
        if self.mapping is not None:
            scale, offset = self.mapping
            if scale != [ 1.0, 1.0 ]:
                self.entries[ 'blender.uvScale' ] = { 'Value': [ scale[ 0 ], scale[ 1 ], 0.0, 0.0 ] }
            if offset != [ 0.0, 0.0 ]:
                self.entries[ 'blender.uvOffset' ] = { 'Value': [ offset[ 0 ], offset[ 1 ], 0.0, 0.0 ] }
        return self.entries, 'surface'

    def walk( self, sock, stack, found ):
        out, end, stack = resolve( sock, stack )
        if out is None:
            return
        node = out.node
        kind = node.type
        if kind == 'BSDF_PRINCIPLED':
            if found[ 'principled' ] is None:
                found[ 'principled' ] = ( node, stack )
            else:
                self.notes.approximate( self.subject, 'second Principled BSDF {} not read'.format( node.name ) )
        elif kind == 'EMISSION':
            if found[ 'emission' ] is None:
                found[ 'emission' ] = ( node, stack )
            else:
                self.notes.approximate( self.subject, 'second Emission {} not read'.format( node.name ) )
        elif kind == 'BSDF_TRANSLUCENT':
            found[ 'translucent' ] = ( node, stack )
        elif kind == 'BSDF_TRANSPARENT':
            return
        elif kind == 'MIX_SHADER':
            factor, first, second = node.inputs[ 0 ], node.inputs[ 1 ], node.inputs[ 2 ]
            first_transparent = self.is_transparent( first, stack )
            second_transparent = self.is_transparent( second, stack )
            if first_transparent and not second_transparent:
                # (1 - f) * transparent + f * surface: the factor is the opacity.
                found[ 'alpha' ] = ( factor, stack )
                self.walk( second, stack, found )
            elif second_transparent and not first_transparent:
                self.notes.approximate( self.subject, 'mix shader {}: transparency in its second slot (opacity 1 - '
                                        'factor) not read, drawn opaque'.format( node.name ) )
                self.walk( first, stack, found )
            else:
                self.notes.approximate( self.subject, 'mix shader {}: both shaders read as one surface'.format(
                    node.name ) )
                self.walk( first, stack, found )
                self.walk( second, stack, found )
        elif kind == 'ADD_SHADER':
            self.notes.approximate( self.subject, 'add shader {}: both shaders read as one surface'.format(
                node.name ) )
            self.walk( node.inputs[ 0 ], stack, found )
            self.walk( node.inputs[ 1 ], stack, found )
        else:
            self.notes.approximate( self.subject, '{} shader {} not read'.format( kind, node.name ) )

    def is_transparent( self, sock, stack ):
        out, end, stack = resolve( sock, stack )
        return out is not None and out.node.type == 'BSDF_TRANSPARENT'

    def read_principled( self, node, stack ):
        self.read_input( input_named( node, 'Base Color' ), stack, 'blender.BaseColor' )
        self.read_scalar( input_named( node, 'Metallic' ), stack, 'blender.Metallic' )
        self.read_scalar( input_named( node, 'Roughness' ), stack, 'blender.Roughness' )
        self.read_normal( input_named( node, 'Normal' ), stack )

        alpha = input_named( node, 'Alpha' )
        if alpha.is_linked:
            self.read_alpha( alpha, stack )
        elif alpha.default_value < 1.0:
            self.notes.approximate( self.subject, 'constant alpha {:.3f} not read, drawn opaque'.format(
                alpha.default_value ) )

        emission = input_named( node, 'Emission Color' )
        strength = input_named( node, 'Emission Strength' )
        constant_strength = constant_of( strength, stack )
        constant_emission = constant_of( emission, stack )
        emits = constant_strength is None or constant_strength[ 0 ] > 0.0
        emits = emits and ( constant_emission is None or max( constant_emission[ :3 ] ) > 0.0 )
        if emits:
            self.read_input( emission, stack, 'blender.Emission' )
            self.read_scalar( strength, stack, 'blender.EmissionStrength' )

        for name in ( 'Subsurface Weight', 'Transmission Weight', 'Coat Weight', 'Sheen Weight' ):
            s = node.inputs.get( name )
            if s is None:
                continue
            value = constant_of( s, stack )
            if value is None or value[ 0 ] > 0.0:
                self.notes.approximate( self.subject, '{} of {} not read'.format( name, node.name ) )

    def read_scalar( self, sock, stack, key ):
        self.read_input( sock, stack, key, scalar=True )

    def read_input( self, sock, stack, key, scalar=False ):
        out, end, stack = resolve( sock, stack )
        if out is None:
            self.entries[ key ] = { 'Value': default_of( end ) }
            return
        traced = self.trace_texture( out, stack, key )
        if traced is None:
            self.entries[ key ] = { 'Value': default_of( sock ) }
            return
        if traced[ 0 ] == 'value':
            self.entries[ key ] = { 'Value': traced[ 1 ] }
            return
        _, image_node, channel, image_stack = traced
        entry = self.texture_entry( image_node, image_stack )
        if entry is None:
            return
        if scalar and channel is not None and channel != 0:
            self.notes.approximate( self.subject, '{} reads channel {} of {}; the template reads its first'.format(
                key, 'RGBA'[ channel ], image_node.image.name ) )
        self.entries[ key ] = entry

    def texture_entry( self, image_node, stack ):
        image = image_node.image
        if image is None:
            raise Refusal( 'material {}: image node {} has no image'.format( self.subject, image_node.name ) )
        path = self.textures.path_of( image )
        if path is None:
            return None
        entry = { 'Texture': path }
        sampler = sampler_of( image_node, self.subject, self.notes )
        if sampler is not None:
            entry[ 'Sampler' ] = sampler
        if image_node.projection != 'FLAT':
            self.notes.approximate( self.subject, 'image node {}: {} projection read as flat UV'.format(
                image_node.name, image_node.projection ) )
        self.read_coordinates( image_node, stack )
        return entry

    def read_coordinates( self, image_node, stack ):
        out, end, stack = resolve( input_named( image_node, 'Vector' ), stack )
        if out is None:
            return
        node = out.node
        if node.type == 'MAPPING':
            if node.vector_type not in ( 'POINT', 'VECTOR' ):
                self.notes.approximate( self.subject, 'mapping {}: {} mapping read as point'.format(
                    node.name, node.vector_type ) )
            location = constant_of( input_named( node, 'Location' ), stack )
            rotation = constant_of( input_named( node, 'Rotation' ), stack )
            scale = constant_of( input_named( node, 'Scale' ), stack )
            if location is None or rotation is None or scale is None:
                self.notes.approximate( self.subject, 'mapping {}: varying transform read as identity'.format(
                    node.name ) )
                return
            if any( abs( r ) > 1e-6 for r in rotation[ :3 ] ):
                self.notes.approximate( self.subject, 'mapping {}: rotation not read'.format( node.name ) )
            mapping = ( [ scale[ 0 ], scale[ 1 ] ], [ location[ 0 ], location[ 1 ] ] )
            if self.mapping is not None and self.mapping != mapping:
                self.notes.approximate( self.subject, 'mapping {}: a second UV transform; the first is used'.format(
                    node.name ) )
            elif self.mapping is None:
                self.mapping = mapping
            out, end, stack = resolve( input_named( node, 'Vector' ), stack )
            if out is None:
                return
            node = out.node
        if node.type == 'UVMAP' or ( node.type == 'TEX_COORD' and out.name == 'UV' ):
            return
        self.notes.approximate( self.subject, 'image node {}: {} coordinates read as UV'.format(
            image_node.name, out.name if node.type == 'TEX_COORD' else node.type ) )

    def trace_texture( self, out, stack, key ):
        """('texture', image node, channel or None, its group stack) / ('value', rgba) / None (procedural,
        noted)."""
        channel = None
        simplified = []
        while True:
            node = out.node
            kind = node.type
            if kind == 'TEX_IMAGE':
                if out.name == 'Alpha':
                    channel = 3
                if simplified:
                    self.notes.approximate( self.subject, '{}: {} between {} and the input not read'.format(
                        key, ', '.join( simplified ), node.image.name if node.image else node.name ) )
                return ( 'texture', node, channel, stack )
            if kind in ( 'VALUE', 'RGB' ) and not simplified:
                return ( 'value', default_of( out ) )
            if kind in ( 'SEPARATE_COLOR', 'SEPRGB', 'SEPXYZ' ):
                if kind == 'SEPARATE_COLOR' and node.mode != 'RGB':
                    simplified.append( '{} ({})'.format( node.name, node.mode ) )
                channel = [ s.identifier for s in node.outputs ].index( out.identifier )
                nxt = node.inputs[ 0 ]
            elif kind in PASS_THROUGH_NODES:
                carried = [ s for name in PASS_THROUGH_NODES[ kind ] for s in node.inputs
                            if s.name == name and s.enabled and s.is_linked ]
                if not carried:
                    self.notes.approximate( self.subject, '{}: {} produces a constant; the input default is '
                                            'used'.format( key, node.name ) )
                    return None
                nxt = carried[ 0 ]
                others = [ '{} {}'.format( s.name, value_text( s, constant_of( s, stack ) ) ) for s in node.inputs
                           if s.enabled and s.identifier != nxt.identifier and hasattr( s, 'default_value' ) ]
                simplified.append( '{} ({})'.format( node.name, ', '.join( others ) ) if others else node.name )
            else:
                self.notes.approximate( self.subject, '{}: {} node {} is procedural; the input default is '
                                        'used'.format( key, kind, node.name ) )
                return None
            out, end, stack = resolve( nxt, stack )
            if out is None:
                self.notes.approximate( self.subject, '{}: {} has no texture behind it; the input default is '
                                        'used'.format( key, node.name ) )
                return None

    def read_normal( self, sock, stack ):
        out, end, stack = resolve( sock, stack )
        if out is None:
            return
        node = out.node
        if node.type == 'BUMP':
            self.notes.approximate( self.subject, 'bump {} not read'.format( node.name ) )
            out, end, stack = resolve( input_named( node, 'Normal' ), stack )
            if out is None:
                return
            node = out.node
        if node.type != 'NORMAL_MAP':
            self.notes.approximate( self.subject, 'normal input fed by {} not read'.format( node.type ) )
            return
        if node.space != 'TANGENT':
            self.notes.approximate( self.subject, 'normal map {}: {} space read as tangent space'.format(
                node.name, node.space ) )
        strength = constant_of( input_named( node, 'Strength' ), stack )
        if strength is None:
            self.notes.approximate( self.subject, 'normal map {}: varying strength read as 1'.format( node.name ) )
            strength = [ 1.0, 0.0, 0.0, 0.0 ]
        color_out, end, color_stack = resolve( input_named( node, 'Color' ), stack )
        if color_out is None:
            return
        traced = self.trace_texture( color_out, color_stack, 'blender.Normal' )
        if traced is None or traced[ 0 ] != 'texture':
            return
        entry = self.texture_entry( traced[ 1 ], traced[ 3 ] )
        if entry is None:
            return
        self.entries[ 'blender.Normal' ] = entry
        self.entries[ 'blender.NormalStrength' ] = { 'Value': strength }

    def read_alpha( self, sock, stack ):
        out, end, stack = resolve( sock, stack )
        if out is None:
            return
        traced = self.trace_texture( out, stack, 'alpha' )
        if traced is None or traced[ 0 ] != 'texture':
            self.notes.approximate( self.subject, 'alpha not fed by a texture: drawn opaque' )
            return
        _, image_node, channel, image_stack = traced
        entry = self.texture_entry( image_node, image_stack )
        if entry is None:
            return
        if channel is None:
            self.notes.approximate( self.subject, 'alpha from the colour of {}: its first channel is read'.format(
                image_node.image.name ) )
            channel = 0
        entry[ 'Value' ] = [ float( channel ), 0.0, 0.0, 0.0 ]
        self.entries[ 'blender.alphaMask' ] = entry
        self.entries[ 'blender.alphaCutoff' ] = { 'Value': [ 0.5, 0.0, 0.0, 0.0 ] }
        self.entries[ 'source.alphaMask' ] = { 'Value': [ 1.0, 0.0, 0.0, 0.0 ] }

    def read_displacement( self, mat, sock ):
        out, end, stack = resolve( sock, [] )
        if out is None:
            return
        node = out.node
        if node.type != 'DISPLACEMENT':
            self.notes.approximate( mat.name, 'displacement by {} not read'.format( node.type ) )
            return
        if mat.displacement_method != 'BUMP':
            self.notes.approximate( mat.name, 'true displacement ({}) read as a height map'.format(
                mat.displacement_method ) )
        height_out, _, height_stack = resolve( input_named( node, 'Height' ), stack )
        if height_out is None:
            return
        traced = self.trace_texture( height_out, height_stack, 'blender.Height' )
        if traced is None or traced[ 0 ] != 'texture':
            return
        entry = self.texture_entry( traced[ 1 ], traced[ 3 ] )
        if entry is None:
            return
        scale = constant_of( input_named( node, 'Scale' ), stack )
        midlevel = constant_of( input_named( node, 'Midlevel' ), stack )
        if scale is None or midlevel is None:
            self.notes.approximate( mat.name, 'displacement {}: varying scale or midlevel not read'.format(
                node.name ) )
            return
        self.entries[ 'blender.Height' ] = entry
        self.entries[ 'blender.HeightScaleCm' ] = { 'Value': [ scale[ 0 ] * CM_PER_UNIT, 0.0, 0.0, 0.0 ] }
        self.entries[ 'blender.HeightCenter' ] = { 'Value': [ midlevel[ 0 ], 0.0, 0.0, 0.0 ] }

    def is_foliage( self, material ):
        entries, kind = self.read( material )
        return kind != 'surface' or 'source.foliage' in entries or 'source.alphaMask' in entries


# Cycles' surface for a slot without a material (a grey diffuse).
DEFAULT_MATERIAL_NAME = 'BlenderDefaultSurface'
DEFAULT_MATERIAL_ENTRIES = {
    'blender.BaseColor': { 'Value': [ 0.8, 0.8, 0.8, 1.0 ] },
    'blender.Roughness': { 'Value': [ 0.5, 0.0, 0.0, 0.0 ] },
    'blender.Metallic': { 'Value': [ 0.0, 0.0, 0.0, 0.0 ] },
}


# --- geometry ----------------------------------------------------------------------------------------------------

def read_mesh( mesh ):
    """Welded submeshes of an evaluated mesh: list of (slot, positions, normals, uvs, triangles) and whether it has
    UVs. Engine units and axes."""
    mesh.calc_loop_triangles()
    triangle_count = len( mesh.loop_triangles )
    loops = np.empty( triangle_count * 3, np.int32 )
    mesh.loop_triangles.foreach_get( 'loops', loops )
    slots = np.empty( triangle_count, np.int32 )
    mesh.loop_triangles.foreach_get( 'material_index', slots )

    loop_count = len( mesh.loops )
    loop_vertex = np.empty( loop_count, np.int32 )
    mesh.loops.foreach_get( 'vertex_index', loop_vertex )
    co = np.empty( len( mesh.vertices ) * 3, np.float32 )
    mesh.vertices.foreach_get( 'co', co )
    co = co.reshape( -1, 3 )
    normals = np.empty( loop_count * 3, np.float32 )
    mesh.corner_normals.foreach_get( 'vector', normals )
    normals = normals.reshape( -1, 3 )
    uv_layer = next( ( l for l in mesh.uv_layers if l.active_render ), None )
    uvs = np.zeros( ( loop_count, 2 ), np.float32 )
    if uv_layer is not None:
        flat = np.empty( loop_count * 2, np.float32 )
        uv_layer.uv.foreach_get( 'vector', flat )
        uvs = flat.reshape( -1, 2 )

    slot_count = max( len( mesh.materials ), 1 )
    slots = np.clip( slots, 0, slot_count - 1 )
    submeshes = []
    for slot in range( slot_count ):
        corners = loops.reshape( -1, 3 )[ slots == slot ].reshape( -1 )
        if corners.size == 0:
            continue
        vertex = loop_vertex[ corners ]
        keys = np.empty( ( corners.size, 6 ), np.int32 )
        keys[ :, 0 ] = vertex
        keys[ :, 1:4 ] = normals[ corners ].view( np.int32 )
        keys[ :, 4:6 ] = uvs[ corners ].view( np.int32 )
        rows = np.ascontiguousarray( keys ).view( np.dtype( ( np.void, keys.dtype.itemsize * 6 ) ) ).reshape( -1 )
        _, first, inverse = np.unique( rows, return_index=True, return_inverse=True )
        # Unique corners in order of first use, so the index buffer walks the vertices forwards.
        order = np.argsort( first )
        rank = np.empty_like( order )
        rank[ order ] = np.arange( order.size )
        triangles = rank[ inverse.reshape( -1 ) ].astype( np.uint32 ).reshape( -1, 3 )
        picked = corners[ first[ order ] ]
        positions = ( co[ loop_vertex[ picked ] ].astype( np.float64 ) @ AXES.T * CM_PER_UNIT ).astype( np.float32 )
        corner_normals = ( normals[ picked ].astype( np.float64 ) @ AXES.T ).astype( np.float32 )
        submeshes.append( ( slot, positions, corner_normals, uvs[ picked ], triangles ) )
    return submeshes, uv_layer is not None, triangle_count


def engine_matrices( blender ):
    """(N, 4, 4) Blender world matrices -> (N, 4, 4) engine matrices C M C^-1."""
    out = np.zeros_like( blender )
    out[ :, :3, :3 ] = AXES @ blender[ :, :3, :3 ] @ AXES.T
    out[ :, :3, 3 ] = ( blender[ :, :3, 3 ] @ AXES.T ) * CM_PER_UNIT
    out[ :, 3, 3 ] = 1.0
    return out


# --- cameras and lights --------------------------------------------------------------------------------------------

def vertical_fov_degrees( camera, scene ):
    render = scene.render
    width = render.resolution_x * render.pixel_aspect_x
    height = render.resolution_y * render.pixel_aspect_y
    fit = camera.sensor_fit
    if fit == 'AUTO':
        fit = 'HORIZONTAL' if width >= height else 'VERTICAL'
        sensor = camera.sensor_width
    else:
        sensor = camera.sensor_width if fit == 'HORIZONTAL' else camera.sensor_height
    if fit == 'HORIZONTAL':
        horizontal = 2.0 * math.atan( sensor * 0.5 / camera.lens )
        return math.degrees( 2.0 * math.atan( math.tan( horizontal * 0.5 ) * height / width ) )
    return math.degrees( 2.0 * math.atan( sensor * 0.5 / camera.lens ) )


def is_animated( ob ):
    while ob is not None:
        if ob.animation_data is not None and ob.animation_data.action is not None:
            return True
        ob = ob.parent
    return False


def read_camera( ob_eval, scene, notes ):
    original = ob_eval.original
    data = ob_eval.data
    if data.type != 'PERSP':
        notes.exclude( original.name, '{} camera: only perspective cameras are read'.format( data.type ) )
        return None
    m = np.array( ob_eval.matrix_world, dtype=np.float64 )
    if abs( data.shift_x ) > 1e-6 or abs( data.shift_y ) > 1e-6:
        notes.approximate( original.name, 'lens shift not read' )
    if data.dof.use_dof:
        notes.approximate( original.name, 'depth of field not read' )
    if is_animated( original ):
        notes.approximate( original.name, 'animation read as its pose at frame {}'.format( scene.frame_current ) )
    return {
        'Name': original.name,
        'Position': list( engine_point( m[ :3, 3 ] ) ),
        'Forward': list( unit( engine_vector( -m[ :3, 2 ] ) ) ),
        'Up': list( unit( engine_vector( m[ :3, 1 ] ) ) ),
        'VerticalFovDegrees': vertical_fov_degrees( data, scene ),
        'NearCm': data.clip_start * CM_PER_UNIT,
        'FarCm': data.clip_end * CM_PER_UNIT,
    }


def read_sun_lamp( ob_eval, notes ):
    original = ob_eval.original
    light = ob_eval.data
    color = np.array( light.color, dtype=np.float64 ) * light.energy
    tree = light.node_tree
    if tree is not None:
        outputs = [ n for n in tree.nodes if n.type == 'OUTPUT_LIGHT' and n.is_active_output ]
        if outputs:
            out, end, stack = resolve( input_named( outputs[ 0 ], 'Surface' ), [] )
            if out is not None and out.node.type == 'EMISSION':
                c = constant_of( input_named( out.node, 'Color' ), stack )
                s = constant_of( input_named( out.node, 'Strength' ), stack )
                if c is None or s is None:
                    notes.approximate( original.name, 'varying light nodes read as their defaults' )
                else:
                    color = color * np.array( c[ :3 ] ) * s[ 0 ]
            elif out is not None:
                notes.approximate( original.name, 'light node {} not read'.format( out.node.type ) )
    peak = float( color.max() )
    if peak <= 0.0:
        notes.exclude( original.name, 'sun lamp without light' )
        return None
    m = np.array( ob_eval.matrix_world, dtype=np.float64 )
    return {
        'Name': original.name,
        'Direction': list( unit( engine_vector( -m[ :3, 2 ] ) ) ),
        'Color': list( color / peak ),
        'IlluminanceLux': peak * LUMENS_PER_WATT,
        'AngularDiameterDegrees': math.degrees( light.angle ),
    }


# --- the render-depsgraph pass ---------------------------------------------------------------------------------------

class Capture:
    def __init__( self, layer_name, materials, notes ):
        self.layer_name = layer_name
        self.materials = materials
        self.notes = notes
        self.groups = {}
        self.order = []
        self.instances = 0
        self.objects = 0
        self.suns = []
        self.cameras = []
        self.player_start = None
        self.layer_objects = set()
        self.camera_location = None
        self.error = None
        self.ran = False

    def run( self, depsgraph ):
        if depsgraph.view_layer.name != self.layer_name:
            return
        self.ran = True
        scene = depsgraph.scene.original
        active_camera = None
        for inst in depsgraph.object_instances:
            if not inst.show_self:
                continue
            ob = inst.object
            if not inst.is_instance:
                self.layer_objects.add( ob.original.name )
            else:
                self.layer_objects.add( inst.parent.original.name )
            if ob.type == 'MESH':
                self.add_placement( inst, ob )
            elif ob.type == 'LIGHT':
                self.add_light( inst, ob )
            elif ob.type == 'CAMERA':
                if inst.is_instance:
                    self.notes.exclude( ob.original.name, 'instanced camera' )
                    continue
                camera = read_camera( ob, scene, self.notes )
                if camera is None:
                    continue
                if scene.camera is not None and ob.original == scene.camera:
                    active_camera = camera
                else:
                    self.cameras.append( camera )
            elif ob.type in ( 'EMPTY', 'ARMATURE', 'LIGHT_PROBE', 'SPEAKER' ):
                continue
            else:
                self.notes.exclude( ob.original.name, '{} object: only meshes are read'.format( ob.type ) )
        if active_camera is None:
            raise Refusal( 'the scene camera is not in view layer {}'.format( self.layer_name ) )
        self.cameras.insert( 0, active_camera )
        self.find_player_start( depsgraph, scene )

    def add_light( self, inst, ob ):
        if inst.is_instance:
            self.notes.exclude( ob.original.name, 'instanced light' )
            return
        if ob.data.type != 'SUN':
            self.notes.exclude( ob.original.name, '{} light: only sun lamps are read'.format( ob.data.type ) )
            return
        sun = read_sun_lamp( ob, self.notes )
        if sun is not None:
            self.suns.append( sun )

    def add_placement( self, inst, ob ):
        mesh = ob.data
        materials = [ s.material.original if s.material else None for s in ob.material_slots ]
        if not materials:
            materials = [ m.original if m else None for m in mesh.materials ]
        key = ( mesh.as_pointer(), tuple( m.as_pointer() if m else 0 for m in materials ) )
        group = self.groups.get( key )
        if group is None:
            group = self.new_group( ob, mesh, materials )
            self.groups[ key ] = group
            self.order.append( key )
        if group is False:
            return
        group[ 'matrices' ].append( np.array( inst.matrix_world, dtype=np.float64 ) )
        group[ 'shadow' ].add( bool( ob.visible_shadow ) )
        if not ob.visible_camera:
            self.notes.approximate( ob.original.name, 'hidden from the camera in the source, visible in the scene' )
        if inst.is_instance:
            self.instances += 1
        else:
            self.objects += 1

    def new_group( self, ob, mesh, materials ):
        kinds = [ self.materials.read( m )[ 1 ] if m else 'surface' for m in materials ]
        if kinds and all( k == 'volume' for k in kinds ):
            self.notes.exclude( ob.original.name, 'volume-only material: volumes are not read' )
            return False
        if any( k == 'volume' for k in kinds ):
            self.notes.approximate( ob.original.name, 'volume-only slots drawn with the default surface' )
        submeshes, has_uv, triangle_count = read_mesh( mesh )
        if not has_uv:
            for slot, *_ in submeshes:
                m = materials[ slot ] if slot < len( materials ) else None
                if m is not None and any( 'Texture' in e for e in self.materials.read( m )[ 0 ].values() ):
                    raise Refusal( 'mesh {} has no UV map but material {} samples a texture'.format(
                        mesh.name, m.name ) )
        return {
            'name': mesh.name, 'object': ob.original.name, 'materials': materials, 'kinds': kinds,
            'submeshes': submeshes, 'has_uv': has_uv, 'triangles': triangle_count, 'matrices': [], 'shadow': set(),
        }

    def find_player_start( self, depsgraph, scene ):
        camera = self.cameras[ 0 ]
        origin = scene.camera.evaluated_get( depsgraph ).matrix_world.translation.copy()
        self.camera_location = origin.copy()
        down = Vector( ( 0.0, 0.0, -1.0 ) )
        for _ in range( PLAYER_START_RECASTS ):
            hit, location, normal, index, hit_object, matrix = scene.ray_cast( depsgraph, origin, down )
            if not hit:
                raise Refusal( 'no ground under camera {}: the ray down from it hits nothing'.format(
                    camera[ 'Name' ] ) )
            if not self.is_walkable( hit_object, index, depsgraph ):
                origin = location.copy()
                origin.z -= 1e-3
                continue
            forward = np.array( camera[ 'Forward' ] )
            self.player_start = {
                'Position': list( engine_point( location ) ),
                'YawDegrees': math.degrees( math.atan2( -forward[ 0 ], -forward[ 2 ] ) ),
            }
            return
        raise Refusal( 'no ground under camera {}: {} foliage hits in a row'.format(
            camera[ 'Name' ], PLAYER_START_RECASTS ) )

    def is_walkable( self, ob, polygon, depsgraph ):
        """False for a hit on foliage: the material of the polygon hit, or - when the index does not name a
        polygon of the object's own evaluated mesh (a hit on generated instance geometry) - any of its materials."""
        if ob.type != 'MESH':
            return True
        evaluated = ob if ob.is_evaluated else ob.evaluated_get( depsgraph )
        slots = [ s.material.original for s in evaluated.material_slots if s.material is not None ]
        polygons = evaluated.data.polygons
        if 0 <= polygon < len( polygons ) and evaluated.material_slots:
            slot = min( polygons[ polygon ].material_index, len( evaluated.material_slots ) - 1 )
            material = evaluated.material_slots[ slot ].material
            slots = [ material.original ] if material is not None else []
        return not any( self.materials.is_foliage( m ) for m in slots )


CAPTURE = None


class DesertSceneCapture( bpy.types.RenderEngine ):
    bl_idname = 'DESERT_SCENE_CAPTURE'
    bl_label = 'Desert scene capture'

    def render( self, depsgraph ):
        # An exception here would be printed and swallowed by Blender; it is kept and raised after the render.
        if CAPTURE.error is not None:
            return
        try:
            CAPTURE.run( depsgraph )
        except Exception as e:
            CAPTURE.error = e


# --- sky -----------------------------------------------------------------------------------------------------------

def other_layer_objects( scene, active_layer, layer_objects ):
    """{object name: view layer name} for objects rendered by another view layer and absent from the active one."""
    found = {}

    def walk( layer_collection, layer_name ):
        if layer_collection.exclude or layer_collection.collection.hide_render:
            return
        for ob in layer_collection.collection.objects:
            if not ob.hide_render and ob.name not in layer_objects and ob.name not in found:
                found[ ob.name ] = layer_name
        for child in layer_collection.children:
            walk( child, layer_name )

    for layer in scene.view_layers:
        if layer.name != active_layer:
            walk( layer.layer_collection, layer.name )
    return found


def emits_an_image( material ):
    if material is None or material.node_tree is None:
        return False
    nodes = material.node_tree.nodes
    return any( n.type == 'EMISSION' for n in nodes ) and any(
        n.type in ( 'TEX_IMAGE', 'TEX_ENVIRONMENT' ) and n.image is not None for n in nodes )


def find_sky_dome( candidates, camera_position ):
    """The mesh of another view layer that encloses the camera and emits an image: what the camera sees as sky."""
    domes = []
    for name in candidates:
        ob = bpy.data.objects[ name ]
        if ob.type != 'MESH' or not any( emits_an_image( s.material ) for s in ob.material_slots ):
            continue
        corners = np.array( [ ob.matrix_world @ v.co for v in ob.data.vertices ] if ob.data.vertices else [] )
        if corners.size == 0:
            continue
        low, high = corners.min( axis=0 ), corners.max( axis=0 )
        if np.all( camera_position > low ) and np.all( camera_position < high ):
            domes.append( ob )
    if len( domes ) > 1:
        raise Refusal( 'several sky domes enclose the camera: {}'.format( ', '.join( d.name for d in domes ) ) )
    return domes[ 0 ] if domes else None


def render_panorama( bucket, name, world, dome, camera_position, frame ):
    """Cycles' own equirectangular view of `world` (and `dome`) from `camera_position`, in the environment
    texture's layout: (H, W, 3) linear radiance in W/m2/sr, row 0 at the bottom."""
    scene = bpy.data.scenes.new( 'DesertSkyBake' )
    scene.frame_set( frame )
    scene.world = world
    scene.render.engine = 'CYCLES'
    scene.render.resolution_x = PANORAMA_WIDTH
    scene.render.resolution_y = PANORAMA_HEIGHT
    scene.render.resolution_percentage = 100
    scene.render.use_compositing = False
    scene.render.use_sequencer = False
    scene.render.film_transparent = False
    scene.render.image_settings.file_format = 'OPEN_EXR'
    scene.render.image_settings.color_depth = '32'
    scene.cycles.samples = PANORAMA_SAMPLES
    scene.cycles.use_adaptive_sampling = False
    scene.cycles.use_denoising = False
    scene.cycles.filter_width = 1.0
    scene.cycles.max_bounces = 0
    scene.view_settings.view_transform = 'Standard'
    scene.view_settings.look = 'None'
    scene.view_settings.exposure = 0.0
    scene.view_settings.gamma = 1.0

    camera_data = bpy.data.cameras.new( 'DesertSkyBake' )
    camera_data.type = 'PANO'
    camera_data.panorama_type = 'EQUIRECTANGULAR'
    camera_data.clip_start = 0.01
    camera_data.clip_end = 1.0e7
    camera = bpy.data.objects.new( 'DesertSkyBake', camera_data )
    # Cycles' equirectangular camera matches the environment texture when it looks along +X with +Z up.
    camera.rotation_euler = ( math.pi / 2.0, 0.0, -math.pi / 2.0 )
    camera.location = camera_position
    scene.collection.objects.link( camera )
    scene.camera = camera
    if dome is not None:
        scene.collection.objects.link( dome )

    target = os.path.join( bucket, '_bake_{}.exr'.format( name ) )
    scene.render.filepath = target
    bpy.ops.render.render( write_still=True, scene=scene.name )
    if not os.path.isfile( target ):
        raise Refusal( 'the {} panorama was not rendered'.format( name ) )
    image = bpy.data.images.load( target )
    pixels = np.empty( PANORAMA_WIDTH * PANORAMA_HEIGHT * 4, np.float32 )
    image.pixels.foreach_get( pixels )
    bpy.data.images.remove( image )
    os.remove( target )
    bpy.data.objects.remove( camera )
    bpy.data.cameras.remove( camera_data )
    bpy.data.scenes.remove( scene )
    return pixels.reshape( PANORAMA_HEIGHT, PANORAMA_WIDTH, 4 )[ :, :, :3 ].astype( np.float64 )


def panorama_geometry( height, width ):
    """Per pixel: Blender world direction (H, W, 3) and solid angle (H, 1), environment-texture layout."""
    elevation = math.pi * ( ( np.arange( height ) + 0.5 ) / height - 0.5 )
    azimuth = math.pi - 2.0 * math.pi * ( np.arange( width ) + 0.5 ) / width
    ce = np.cos( elevation )[ :, None ]
    direction = np.stack( [ ce * np.cos( azimuth )[ None, : ], ce * np.sin( azimuth )[ None, : ],
                            np.broadcast_to( np.sin( elevation )[ :, None ], ( height, width ) ) ], axis=-1 )
    solid_angle = ce * ( math.pi / height ) * ( 2.0 * math.pi / width )
    return direction, solid_angle


def sun_lobe( radiance ):
    """Mask (H, W) of the connected region above LOBE_THRESHOLD of the brightest pixel, or None when that region is
    not compact (no sun in the panorama)."""
    height, width, _ = radiance.shape
    luminance = radiance @ LUMINANCE
    row, col = np.unravel_index( int( np.argmax( luminance ) ), luminance.shape )
    threshold = LOBE_THRESHOLD * luminance[ row, col ]
    if threshold <= 0.0:
        return None
    half_rows = int( height * LOBE_WINDOW_DEGREES / 180.0 )
    half_cols = int( width * LOBE_WINDOW_DEGREES / 360.0 )
    rows = np.clip( np.arange( row - half_rows, row + half_rows + 1 ), 0, height - 1 )
    cols = np.arange( col - half_cols, col + half_cols + 1 ) % width
    above = luminance[ np.ix_( rows, cols ) ] > threshold
    region = np.zeros_like( above )
    region[ half_rows, half_cols ] = True
    while True:
        grown = region.copy()
        grown[ 1:, : ] |= region[ :-1, : ]
        grown[ :-1, : ] |= region[ 1:, : ]
        grown[ :, 1: ] |= region[ :, :-1 ]
        grown[ :, :-1 ] |= region[ :, 1: ]
        grown &= above
        if np.array_equal( grown, region ):
            break
        region = grown
    if region[ 0, : ].any() or region[ -1, : ].any() or region[ :, 0 ].any() or region[ :, -1 ].any():
        return None
    mask = np.zeros( ( height, width ), bool )
    mask[ np.ix_( rows, cols ) ] |= region
    return mask


def lobe_sun( name, radiance, mask, direction, solid_angle ):
    weight = solid_angle * np.ones( mask.shape )
    irradiance = ( radiance[ mask ] * weight[ mask ][ :, None ] ).sum( axis=0 )
    luminance = radiance[ mask ] @ LUMINANCE
    to_sun = unit( ( direction[ mask ] * ( luminance * weight[ mask ] )[ :, None ] ).sum( axis=0 ) )
    omega = float( weight[ mask ].sum() )
    peak = float( irradiance.max() )
    return {
        'Name': name,
        'Direction': list( unit( engine_vector( -to_sun ) ) ),
        'Color': list( irradiance / peak ),
        'IlluminanceLux': peak * LUMENS_PER_WATT,
        'AngularDiameterDegrees': math.degrees( 2.0 * math.sqrt( omega / math.pi ) ),
    }


def upward_irradiance( radiance, direction, solid_angle, mask=None ):
    weight = np.maximum( direction[ :, :, 2 ], 0.0 ) * solid_angle
    if mask is not None:
        weight = weight * mask
    return ( radiance * weight[ :, :, None ] ).sum( axis=( 0, 1 ) )


def cut_lobe( radiance, mask ):
    """The panorama with the lobe replaced by the mean of the ring of pixels around it."""
    ring = mask.copy()
    for _ in range( 2 ):
        grown = ring.copy()
        grown[ 1:, : ] |= ring[ :-1, : ]
        grown[ :-1, : ] |= ring[ 1:, : ]
        grown |= np.roll( ring, 1, axis=1 ) | np.roll( ring, -1, axis=1 )
        ring = grown
    ring &= ~mask
    cut = radiance.copy()
    cut[ mask ] = radiance[ ring ].mean( axis=0 )
    return cut


def write_hdr( path, radiance ):
    height, width, _ = radiance.shape
    rgba = np.ones( ( height, width, 4 ), np.float32 )
    rgba[ :, :, :3 ] = radiance
    image = bpy.data.images.new( 'DesertSky', width, height, alpha=False, float_buffer=True )
    image.pixels.foreach_set( rgba.reshape( -1 ) )
    image.filepath_raw = path
    image.file_format = 'HDR'
    image.save()
    bpy.data.images.remove( image )
    if not os.path.isfile( path ):
        raise Refusal( 'the sky panorama {} was not written'.format( path ) )


def read_sky( bucket, scene, dome, camera_position, notes ):
    """(sky dict or None, suns from the lighting environment)."""
    world = scene.world
    if world is None and dome is None:
        notes.approximate( scene.name, 'no world and no sky dome: the scene has no sky' )
        return None, []
    frame = scene.frame_current
    direction, solid_angle = panorama_geometry( PANORAMA_HEIGHT, PANORAMA_WIDTH )
    suns = []
    lighting = render_panorama( bucket, 'lighting', world, None, camera_position, frame ) if world else None
    lighting_up = np.zeros( 3 )
    if lighting is not None:
        lighting_up = upward_irradiance( lighting, direction, solid_angle )
        mask = sun_lobe( lighting )
        if mask is not None:
            suns.append( lobe_sun( '{} sun'.format( world.name ), lighting, mask, direction, solid_angle ) )
            lighting_up = lighting_up - upward_irradiance( lighting, direction, solid_angle, mask )
    if dome is not None:
        visible = render_panorama( bucket, 'visible', None, dome, camera_position, frame )
        notes.exclude( dome.name, 'sky dome: read as the visible sky panorama' )
    else:
        visible = lighting
    mask = sun_lobe( visible )
    if mask is not None:
        visible = cut_lobe( visible, mask )
    visible_up = float( upward_irradiance( visible, direction, solid_angle ) @ LUMINANCE )
    if visible_up <= 0.0:
        raise Refusal( 'the visible sky panorama is black' )
    # The panorama is drawn as it is seen (Intensity 1); what it lights with is the lighting environment's upward
    # irradiance over the visible sky's, a scale on the lighting alone (SkyboxComponent::LightingScale).
    lighting_scale = float( lighting_up @ LUMINANCE ) / visible_up
    write_hdr( os.path.join( bucket, 'sky.hdr' ), visible * LUMENS_PER_WATT )
    return { 'Panorama': 'sky.hdr', 'RotationDegrees': 0.0, 'Intensity': 1.0, 'LightingScale': lighting_scale }, suns


def read_view( scene, engine, notes ):
    """The source's display transform and exposure, read before the capture engine replaces the render engine.
    LumensPerWatt rides along so the reader turns the exposure into a luminance with this file's one constant."""
    view = scene.view_settings
    if view.look != 'None':
        notes.approximate( scene.name, 'view look {}: the engine has no look; the transform is used without it'.format(
            view.look ) )
    if view.gamma != 1.0:
        notes.approximate( scene.name, 'view gamma {:g}: not carried'.format( view.gamma ) )
    if view.use_curve_mapping:
        notes.approximate( scene.name, 'view curves: not carried' )
    film_exposure = float( scene.cycles.film_exposure ) if engine == 'CYCLES' else 1.0
    return { 'Transform': view.view_transform, 'ExposureEV': float( view.exposure ), 'FilmExposure': film_exposure,
             'LumensPerWatt': LUMENS_PER_WATT }


# --- main ----------------------------------------------------------------------------------------------------------

def export( bucket, extensions ):
    global CM_PER_UNIT
    CM_PER_UNIT = 100.0 * bpy.context.scene.unit_settings.scale_length
    global CAPTURE
    scene = bpy.context.scene
    layer = bpy.context.view_layer
    notes = Notes()
    textures = Textures( bucket, extensions, notes )
    materials = MaterialReader( textures, notes )
    CAPTURE = Capture( layer.name, materials, notes )

    view = read_view( scene, scene.render.engine, notes )
    bpy.utils.register_class( DesertSceneCapture )
    scene.render.engine = DesertSceneCapture.bl_idname
    scene.render.resolution_percentage = 1
    scene.render.use_compositing = False
    scene.render.use_sequencer = False
    for other in scene.view_layers:
        other.use = other.name == layer.name
    bpy.ops.render.render( write_still=False )
    if CAPTURE.error is not None:
        raise CAPTURE.error
    if not CAPTURE.ran:
        raise Refusal( 'view layer {} was not rendered'.format( layer.name ) )
    if textures.missing:
        raise Refusal( 'textures missing on disk: {}'.format( '; '.join( textures.missing ) ) )

    others = other_layer_objects( scene, layer.name, CAPTURE.layer_objects )
    dome = find_sky_dome( others, np.array( CAPTURE.camera_location ) )
    for name, layer_name in sorted( others.items() ):
        if dome is None or name != dome.name:
            notes.exclude( name, 'only in view layer {}, the scene is view layer {}'.format( layer_name, layer.name ) )
    sky, lobe_suns = read_sky( bucket, scene, dome, CAPTURE.camera_location, notes )

    # Materials: one row per distinct material the meshes use, the default surface for empty slots.
    material_rows = []
    material_index = {}

    def material_row( m ):
        key = m.as_pointer() if m else 0
        if key not in material_index:
            material_index[ key ] = len( material_rows )
            if m is None:
                entries = DEFAULT_MATERIAL_ENTRIES
                name = DEFAULT_MATERIAL_NAME
            else:
                entries, kind = materials.read( m )
                name = m.name
                if kind == 'volume':
                    entries = DEFAULT_MATERIAL_ENTRIES
                    name = DEFAULT_MATERIAL_NAME
            material_rows.append( { 'Name': name, 'Entries': [ dict( { 'Key': k }, **v ) for k, v in
                                                                 sorted( entries.items() ) ] } )
        return material_index[ key ]

    os.makedirs( os.path.join( bucket, 'meshes' ), exist_ok=True )
    mesh_rows = []
    matrices = []
    names = set()
    triangles = 0
    for n, key in enumerate( k for k in CAPTURE.order if CAPTURE.groups[ k ] is not False ):
        group = CAPTURE.groups[ key ]
        blender = np.stack( group[ 'matrices' ] )
        if np.any( np.linalg.det( blender[ :, :3, :3 ] ) < 0.0 ):
            raise Refusal( 'mesh {} is placed mirrored (negative scale): mirrored placements are not read'.format(
                group[ 'name' ] ) )
        matrices.append( engine_matrices( blender ) )
        name = group[ 'name' ]
        unique = name
        suffix = 2
        while unique in names:
            unique = '{}#{}'.format( name, suffix )
            suffix += 1
        names.add( unique )
        file_name = 'meshes/{}.bin'.format( n )
        submesh_rows = []
        with open( os.path.join( bucket, file_name ), 'wb' ) as f:
            for slot, positions, normals, uvs, tris in group[ 'submeshes' ]:
                vertices = np.concatenate( [ positions, normals, uvs ], axis=1 ).astype( np.float32 )
                f.write( np.ascontiguousarray( vertices ).tobytes() )
            for slot, positions, normals, uvs, tris in group[ 'submeshes' ]:
                f.write( np.ascontiguousarray( tris, dtype=np.uint32 ).tobytes() )
        for slot, positions, normals, uvs, tris in group[ 'submeshes' ]:
            m = group[ 'materials' ][ slot ] if slot < len( group[ 'materials' ] ) else None
            if m is None:
                notes.approximate( group[ 'object' ], 'slot {} without a material: the default surface'.format(
                    slot ) )
            submesh_rows.append( { 'Material': material_row( m ), 'VertexCount': int( positions.shape[ 0 ] ),
                                   'TriangleCount': int( tris.shape[ 0 ] ) } )
        shadow = group[ 'shadow' ]
        if len( shadow ) > 1:
            notes.approximate( unique, 'some placements hidden from shadow rays: all cast shadows' )
        triangles += group[ 'triangles' ]
        mesh_rows.append( { 'Name': unique, 'File': file_name, 'HasUV': group[ 'has_uv' ],
                            'CastShadows': True in shadow, 'PlacementCount': len( group[ 'matrices' ] ),
                            'Submeshes': submesh_rows } )

    with open( os.path.join( bucket, 'placements.bin' ), 'wb' ) as f:
        for block in matrices:
            f.write( np.ascontiguousarray( block.transpose( 0, 2, 1 ), dtype=np.float32 ).tobytes() )

    manifest = {
        'Version': FORMAT_VERSION,
        'Frame': scene.frame_current,
        'ViewLayer': layer.name,
        'Census': { 'Instances': CAPTURE.instances, 'Objects': CAPTURE.objects, 'UniqueMeshes': len( mesh_rows ),
                    'Triangles': triangles },
        'Meshes': mesh_rows,
        'Materials': material_rows,
        # Every file besides the .blend the result depends on: source images and linked libraries.
        'Sources': textures.sources + [ os.path.normpath( bpy.path.abspath( lib.filepath ) ) for lib in
                                        bpy.data.libraries ],
        'Suns': lobe_suns + CAPTURE.suns,
        'Sky': sky,
        'View': view,
        'Cameras': CAPTURE.cameras,
        'PlayerStart': CAPTURE.player_start[ 'Position' ],
        'PlayerStartYawDegrees': CAPTURE.player_start[ 'YawDegrees' ],
        'Excluded': notes.excluded,
        'Approximated': notes.approximated,
    }
    with open( os.path.join( bucket, 'manifest.json' ), 'w', encoding='utf-8' ) as f:
        json.dump( manifest, f, indent=1 )
    print( 'BlendSceneExport: {} meshes, {} instances, {} objects, {} triangles, {} materials'.format(
        len( mesh_rows ), CAPTURE.instances, CAPTURE.objects, triangles, len( material_rows ) ) )


def main():
    arguments = sys.argv[ sys.argv.index( '--' ) + 1: ]
    if len( arguments ) < 2:
        raise SystemExit( 'usage: blender <file> --python BlendSceneExport.py -- <bucket> <extension>...' )
    bucket = arguments[ 0 ]
    extensions = { e.lower() for e in arguments[ 1: ] }
    os.makedirs( bucket, exist_ok=True )
    try:
        export( bucket, extensions )
    except Refusal as refusal:
        with open( os.path.join( bucket, 'refusal.txt' ), 'w', encoding='utf-8' ) as f:
            f.write( str( refusal ) )
        raise


main()
