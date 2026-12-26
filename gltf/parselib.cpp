#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

// copycd:: Mesh/Metadata declarations; has to be included before the implementation sections below
#include "gltfpack.h"

#include <ctype.h>
#include <stdio.h>

#include <algorithm>

#define CGLTF_IMPLEMENTATION
#include "../extern/cgltf.h"

#define FAST_OBJ_IMPLEMENTATION
#include "../extern/fast_obj.h"

#define MICRO_PLY_IMPL
#include "../extern/micro_ply.h"

#undef CGLTF_IMPLEMENTATION
#undef FAST_OBJ_IMPLEMENTATION
#undef MICRO_PLY_IMPL

// copycd:: a property that marks curved parts whose surfaces were cut into flat triangles; DiTAP Builder adds it, and the viewer uses it to draw
//          these parts smooth again. unlike other properties it changes the picture when it's lost, so it's kept even without -kf.
static const char* kCurveMark = "ccdCurve";

// copycd:: parsing half of -kf (keep EXT_mesh_features and EXT_structural_metadata).
//          cgltf only keeps the raw JSON text of extensions it doesn't know, so the text has to be tokenized again;
//          this lives here because the JSON parser (jsmn) inside cgltf.h is only visible to this file.
static bool parseJsonTokens(const char* json, std::vector<jsmntok_t>& tokens)
{
	size_t length = strlen(json);

	jsmn_parser parser;
	jsmn_init(&parser);
	int count = jsmn_parse(&parser, json, length, NULL, 0);
	if (count <= 0)
		return false;

	// an extra UNDEFINED token at the end stops cgltf_skip_json on malformed inputs, same as in cgltf_parse_json
	tokens.resize(count + 1);

	jsmn_init(&parser);
	if (jsmn_parse(&parser, json, length, &tokens[0], count) != count)
		return false;

	tokens[count].type = JSMN_UNDEFINED;
	return true;
}

static bool isJsonKey(const jsmntok_t& token)
{
	return token.type == JSMN_STRING && token.size > 0;
}

static bool isJsonString(const char* json, const jsmntok_t& token, const char* value)
{
	return cgltf_json_strcmp(&token, reinterpret_cast<const uint8_t*>(json), value) == 0;
}

// returns the token index of the value, or -1 if the object doesn't have this key
static int findJsonMember(const char* json, const std::vector<jsmntok_t>& tokens, int object, const char* key)
{
	if (tokens[object].type != JSMN_OBJECT)
		return -1;

	int it = object + 1;

	for (int i = 0; i < tokens[object].size; ++i)
	{
		if (!isJsonKey(tokens[it]))
			return -1;

		if (isJsonString(json, tokens[it], key))
			return it + 1;

		it = cgltf_skip_json(&tokens[0], it + 1);
		if (it < 0)
			return -1;
	}

	return -1;
}

const char* findExtension(const cgltf_extension* extensions, size_t count, const char* name)
{
	for (size_t i = 0; i < count; ++i)
		if (extensions[i].name && strcmp(extensions[i].name, name) == 0)
			return extensions[i].data;

	return NULL;
}

const char* parseMeshFeatures(const cgltf_primitive& primitive, const Mesh& mesh, const char** error)
{
	*error = NULL;

	const char* json = findExtension(primitive.extensions, primitive.extensions_count, "EXT_mesh_features");
	if (!json)
		return NULL;

	std::vector<jsmntok_t> tokens;
	int ids = parseJsonTokens(json, tokens) ? findJsonMember(json, tokens, 0, "featureIds") : -1;

	if (ids < 0 || tokens[ids].type != JSMN_ARRAY)
	{
		*error = "it is invalid";
		return NULL;
	}

	int it = ids + 1;

	for (int i = 0; i < tokens[ids].size; ++i)
	{
		int attribute = findJsonMember(json, tokens, it, "attribute");

		// texture indices change when textures are processed, and implicit ids (no attribute, no texture) are vertex indices that change when vertices are reordered
		if (attribute < 0 || tokens[attribute].type != JSMN_PRIMITIVE)
		{
			*error = "only feature ids stored in vertex attributes are supported";
			return NULL;
		}

		int index = cgltf_json_to_int(&tokens[attribute], reinterpret_cast<const uint8_t*>(json));
		bool found = false;

		for (size_t j = 0; j < mesh.streams.size(); ++j)
			found |= mesh.streams[j].type == cgltf_attribute_type_featureid && mesh.streams[j].index == index && mesh.streams[j].target == 0;

		if (!found)
		{
			*error = "it refers to a missing _FEATURE_ID attribute";
			return NULL;
		}

		it = cgltf_skip_json(&tokens[0], it);
		assert(it > 0);
	}

	return json;
}

// copies the property tables from json to metadata, taking out buffer view indices and saving the contents of these views
static bool parsePropertyTables(const cgltf_data* data, const char* json, const std::vector<jsmntok_t>& tokens, int tables, std::vector<int>& views, Metadata& metadata)
{
	if (tokens[tables].type != JSMN_ARRAY)
		return false;

	ptrdiff_t cursor = tokens[tables].start;
	int table = tables + 1;

	for (int i = 0; i < tokens[tables].size; ++i)
	{
		int properties = findJsonMember(json, tokens, table, "properties");

		if (properties >= 0 && tokens[properties].type != JSMN_OBJECT)
			return false;

		int property = properties + 1;

		for (int j = 0; properties >= 0 && j < tokens[properties].size; ++j)
		{
			if (!isJsonKey(tokens[property]) || tokens[property + 1].type != JSMN_OBJECT)
				return false;

			int member = property + 2;

			for (int k = 0; k < tokens[property + 1].size; ++k)
			{
				if (!isJsonKey(tokens[member]))
					return false;

				if (isJsonString(json, tokens[member], "values") || isJsonString(json, tokens[member], "arrayOffsets") || isJsonString(json, tokens[member], "stringOffsets"))
				{
					const jsmntok_t& value = tokens[member + 1];

					if (value.type != JSMN_PRIMITIVE || !isdigit(json[value.start]))
						return false;

					size_t index = cgltf_json_to_size(&value, reinterpret_cast<const uint8_t*>(json));
					if (index >= data->buffer_views_count)
						return false;

					if (views[index] < 0)
					{
						const cgltf_buffer_view& view = data->buffer_views[index];
						const uint8_t* contents = cgltf_buffer_view_data(&view);
						if (!contents)
							return false;

						views[index] = int(metadata.views.size());
						metadata.views.push_back(std::string(reinterpret_cast<const char*>(contents), view.size));
					}

					metadata.json.append(json + cursor, value.start - cursor);
					metadata.refs.push_back(std::make_pair(metadata.json.size(), size_t(views[index])));
					cursor = value.end;
				}

				member = cgltf_skip_json(&tokens[0], member + 1);
				if (member < 0)
					return false;
			}

			property = member;
		}

		table = cgltf_skip_json(&tokens[0], table);
		if (table < 0)
			return false;
	}

	metadata.json.append(json + cursor, tokens[tables].end - cursor);
	return true;
}

static bool parseMetadata(const cgltf_data* data, const char* json, Metadata& metadata)
{
	std::vector<jsmntok_t> tokens;
	if (!parseJsonTokens(json, tokens) || tokens[0].type != JSMN_OBJECT)
		return false;

	std::vector<int> views(data->buffer_views_count, -1);

	metadata.json = "{";

	int it = 1;

	for (int i = 0; i < tokens[0].size; ++i)
	{
		const jsmntok_t& key = tokens[it];
		if (!isJsonKey(key))
			return false;

		const jsmntok_t& value = tokens[it + 1];
		int next = cgltf_skip_json(&tokens[0], it + 1);
		if (next < 0)
			return false;

		// these refer to textures and custom vertex attributes; gltfpack renumbers the former and discards the latter
		if (isJsonString(json, key, "propertyTextures") || isJsonString(json, key, "propertyAttributes"))
		{
			fprintf(stderr, "Warning: %.*s in EXT_structural_metadata is not supported and will be skipped\n", int(key.end - key.start), json + key.start);
			it = next;
			continue;
		}

		// quotes are not a part of the token
		comma(metadata.json);
		metadata.json.append(json + key.start - 1, key.end - key.start + 2);
		metadata.json += ':';

		int quote = value.type == JSMN_STRING;

		if (!isJsonString(json, key, "propertyTables"))
			metadata.json.append(json + value.start - quote, value.end - value.start + quote * 2);
		else if (!parsePropertyTables(data, json, tokens, it + 1, views, metadata))
			return false;

		it = next;
	}

	metadata.json += '}';
	return true;
}

bool parseMetadata(const cgltf_data* data, Metadata& metadata)
{
	for (size_t i = 0; i < data->nodes_count; ++i)
		if (findExtension(data->nodes[i].extensions, data->nodes[i].extensions_count, "EXT_instance_features"))
		{
			fprintf(stderr, "Warning: EXT_instance_features is not supported and will be skipped\n");
			break;
		}

	const char* json = findExtension(data->data_extensions, data->data_extensions_count, "EXT_structural_metadata");

	return !json || parseMetadata(data, json, metadata);
}

// finds properties of each class (members of an object) or of each property table (elements of an array)
static bool findProperties(const char* json, const std::vector<jsmntok_t>& tokens, int items, std::vector<int>& result)
{
	int it = items + 1;

	for (int i = 0; i < tokens[items].size; ++i)
	{
		if (tokens[items].type == JSMN_OBJECT && !isJsonKey(tokens[it++]))
			return false;

		int properties = findJsonMember(json, tokens, it, "properties");

		if (properties >= 0 && tokens[properties].type != JSMN_OBJECT)
			return false;

		if (properties >= 0)
			result.push_back(properties);

		it = cgltf_skip_json(&tokens[0], it);
		if (it < 0)
			return false;
	}

	return true;
}

// copies EXT_structural_metadata without properties other than kCurveMark
static bool filterCurveMarks(const char* json, std::string& result)
{
	std::vector<jsmntok_t> tokens;
	if (!parseJsonTokens(json, tokens))
		return false;

	int schema = findJsonMember(json, tokens, 0, "schema");
	int classes = schema < 0 ? -1 : findJsonMember(json, tokens, schema, "classes");
	int tables = findJsonMember(json, tokens, 0, "propertyTables");

	std::vector<int> properties;

	if (classes >= 0 && !findProperties(json, tokens, classes, properties))
		return false;

	if (tables >= 0 && !findProperties(json, tokens, tables, properties))
		return false;

	// the schema can be before or after the tables
	std::sort(properties.begin(), properties.end());

	ptrdiff_t cursor = 0;

	for (size_t i = 0; i < properties.size(); ++i)
	{
		const jsmntok_t& object = tokens[properties[i]];
		int mark = findJsonMember(json, tokens, properties[i], kCurveMark);

		// braces are a part of the token
		result.append(json + cursor, object.start + 1 - cursor);
		cursor = object.end - 1;

		if (mark < 0)
			continue;

		if (tokens[mark].type != JSMN_OBJECT)
			return false;

		result += '"';
		result += kCurveMark;
		result += "\":";
		result.append(json + tokens[mark].start, tokens[mark].end - tokens[mark].start);
	}

	result.append(json + cursor);
	return true;
}

void parseCurveMarks(const cgltf_data* data, Metadata& metadata)
{
	const char* json = findExtension(data->data_extensions, data->data_extensions_count, "EXT_structural_metadata");

	// files without the marks have to be processed as if the extension wasn't there, even when it's invalid
	if (!json || !strstr(json, kCurveMark))
		return;

	std::string marks;
	bool valid = filterCurveMarks(json, marks) && parseMetadata(data, marks.c_str(), metadata);

	if (!valid)
		fprintf(stderr, "Warning: ignoring %s because EXT_structural_metadata is invalid\n", kCurveMark);

	// no views means that none of the tables have the mark
	if (!valid || metadata.views.empty())
		metadata = Metadata();
}

static bool parseSurfaceRef(const char* json, const jsmntok_t& value, bool material, size_t count, Surfaces& surfaces)
{
	if (value.type != JSMN_PRIMITIVE)
		return false;

	for (ptrdiff_t i = value.start; i < value.end; ++i)
		if (!isdigit(json[i]))
			return false;

	size_t index = cgltf_json_to_size(&value, reinterpret_cast<const uint8_t*>(json));

	Surfaces::Ref ref = {size_t(value.start), size_t(value.end), material, index};
	surfaces.refs.push_back(ref);

	return index < count;
}

// copycd:: finds the numbers that have to change in EXT_parametric_surfaces, and saves the contents of its buffers since they are freed after parsing
bool parseSurfaces(const cgltf_data* data, Surfaces& surfaces)
{
	const char* json = findExtension(data->data_extensions, data->data_extensions_count, "EXT_parametric_surfaces");
	if (!json)
		return true;

	std::vector<jsmntok_t> tokens;
	if (!parseJsonTokens(json, tokens))
		return false;

	int buffers = findJsonMember(json, tokens, 0, "buffers");
	int faces = findJsonMember(json, tokens, 0, "faces");

	if ((buffers >= 0 && tokens[buffers].type != JSMN_OBJECT) || (faces >= 0 && tokens[faces].type != JSMN_ARRAY))
		return false;

	for (int i = 0; buffers >= 0 && i < tokens[buffers].size; ++i)
	{
		// every value is a number, so a pair always takes two tokens
		int it = buffers + 1 + i * 2;

		if (!isJsonKey(tokens[it]) || !parseSurfaceRef(json, tokens[it + 1], false, data->accessors_count, surfaces))
			return false;

		const cgltf_accessor& accessor = data->accessors[surfaces.refs.back().index];
		const uint8_t* contents = accessor.buffer_view && !accessor.is_sparse ? cgltf_buffer_view_data(accessor.buffer_view) : NULL;
		if (!contents)
			return false;

		surfaces.refs.back().index = surfaces.buffers.size();
		surfaces.buffers.push_back(Surfaces::Buffer());

		Surfaces::Buffer& buffer = surfaces.buffers.back();
		buffer.accessor = &accessor;

		size_t size = cgltf_calc_size(accessor.type, accessor.component_type);

		for (size_t j = 0; j < accessor.count; ++j)
			buffer.data.append(reinterpret_cast<const char*>(contents) + accessor.offset + accessor.stride * j, size);
	}

	int face = faces + 1;

	for (int i = 0; faces >= 0 && i < tokens[faces].size; ++i)
	{
		int material = findJsonMember(json, tokens, face, "material");

		if (material >= 0 && !parseSurfaceRef(json, tokens[material], true, data->materials_count, surfaces))
			return false;

		face = cgltf_skip_json(&tokens[0], face);
		if (face < 0)
			return false;
	}

	// buffers can be before or after the faces
	std::sort(surfaces.refs.begin(), surfaces.refs.end(), [](const Surfaces::Ref& l, const Surfaces::Ref& r) { return l.start < r.start; });

	surfaces.json = json;
	return true;
}

static unsigned int parseHex4(const char* text)
{
	unsigned int result = 0;

	for (int i = 0; i < 4; ++i)
		result = result * 16 + cgltf_unhex(text[i]);

	return result;
}

// escape sequences are already validated by jsmn
// cgltf_decode_string is not used because it doesn't combine surrogate pairs (\uD83D\uDE00), which results in invalid UTF-8
static std::string decodeJsonString(const char* json, const jsmntok_t& token)
{
	std::string result;

	for (ptrdiff_t i = token.start; i < token.end; ++i)
	{
		if (json[i] != '\\')
		{
			result += json[i];
			continue;
		}

		switch (json[++i])
		{
		case 'b':
			result += '\b';
			break;
		case 'f':
			result += '\f';
			break;
		case 'n':
			result += '\n';
			break;
		case 'r':
			result += '\r';
			break;
		case 't':
			result += '\t';
			break;
		case 'u':
		{
			unsigned int code = parseHex4(json + i + 1);
			i += 4;

			if (code >= 0xd800 && code < 0xdc00 && i + 6 < token.end && json[i + 1] == '\\' && json[i + 2] == 'u')
			{
				unsigned int low = parseHex4(json + i + 3);

				if (low >= 0xdc00 && low < 0xe000)
				{
					code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
					i += 6;
				}
			}

			if (code < 0x80)
			{
				result += char(code);
			}
			else if (code < 0x800)
			{
				result += char(0xc0 | (code >> 6));
				result += char(0x80 | (code & 0x3f));
			}
			else if (code < 0x10000)
			{
				result += char(0xe0 | (code >> 12));
				result += char(0x80 | ((code >> 6) & 0x3f));
				result += char(0x80 | (code & 0x3f));
			}
			else
			{
				result += char(0xf0 | (code >> 18));
				result += char(0x80 | ((code >> 12) & 0x3f));
				result += char(0x80 | ((code >> 6) & 0x3f));
				result += char(0x80 | (code & 0x3f));
			}
			break;
		}
		default:
			result += json[i]; // quote, slash or backslash
		}
	}

	return result;
}

// copycd:: the input of the list mode (gltfpackFolder)
bool parseFileList(const char* path, std::vector<std::string>& files, const char** error)
{
	std::string text;
	if (!readFile(path, text))
	{
		*error = "file not found or empty";
		return false;
	}

	*error = "it has to be a JSON array of file paths";

	// jsmn doesn't expect the byte order mark that .NET and other tools may write
	const char* json = text.c_str();
	if (strncmp(json, "\xef\xbb\xbf", 3) == 0)
		json += 3;

	std::vector<jsmntok_t> tokens;
	if (!parseJsonTokens(json, tokens) || tokens[0].type != JSMN_ARRAY)
		return false;

	// the array, its elements and the terminator; nested values or a second document would add more tokens
	if (tokens.size() != size_t(tokens[0].size) + 2)
		return false;

	for (int i = 0; i < tokens[0].size; ++i)
	{
		if (tokens[i + 1].type != JSMN_STRING)
			return false;

		files.push_back(decodeJsonString(json, tokens[i + 1]));
	}

	*error = NULL;
	return true;
}
