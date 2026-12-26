// This file is part of gltfpack; see gltfpack.h for version/license details
#include "gltfpack.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __wasi__
#include <unistd.h>
#endif

#include "../src/meshoptimizer.h"

// copycd::. need to change when programe is changed.
auto programVersion = "5.2612.26";

std::string getVersion()
{
	char result[32];
	// copycd:: windows에서 컴파일에러나서.
#ifdef _WIN32
	sprintf_s(result, sizeof(result), "%d.%d.2612", MESHOPTIMIZER_VERSION / 1000, (MESHOPTIMIZER_VERSION % 1000) / 10);
#else
	snprintf(result, sizeof(result), "%d.%d.2612", MESHOPTIMIZER_VERSION / 1000, (MESHOPTIMIZER_VERSION % 1000) / 10);
#endif
	return result;
}

static void finalizeBufferViews(std::string& json, std::vector<BufferView>& views, std::string& bin, std::string* fallback, size_t& fallback_size, const char* meshopt_ext, int attribute_level)
{
	for (size_t i = 0; i < views.size(); ++i)
	{
		BufferView& view = views[i];

		size_t bin_offset = bin.size();
		size_t fallback_offset = fallback_size;

		size_t count = view.data.size() / view.stride;

		if (view.compression == BufferView::Compression_None)
		{
			bin += view.data;
		}
		else
		{
			switch (view.compression)
			{
			case BufferView::Compression_Attribute:
				compressVertexStream(bin, view.data, count, view.stride, attribute_level);
				break;
			case BufferView::Compression_Index:
				compressIndexStream(bin, view.data, count, view.stride);
				break;
			case BufferView::Compression_IndexSequence:
				compressIndexSequence(bin, view.data, count, view.stride);
				break;
			default:
				assert(!"Unknown compression type");
			}

			if (fallback)
				*fallback += view.data;
			fallback_size += view.data.size();
		}

		size_t raw_offset = (view.compression != BufferView::Compression_None) ? fallback_offset : bin_offset;

		comma(json);
		writeBufferView(json, view.kind, view.filter, count, view.stride, raw_offset, view.data.size(), view.compression, bin_offset, bin.size() - bin_offset, meshopt_ext);

		// record written bytes for statistics
		view.bytes = bin.size() - bin_offset;

		// align each bufferView by 4 bytes
		bin.resize((bin.size() + 3) & ~3);
		if (fallback)
			fallback->resize((fallback->size() + 3) & ~3);
		fallback_size = (fallback_size + 3) & ~3;
	}
}

static void printMeshStats(const std::vector<Mesh>& meshes, const char* name)
{
	size_t mesh_triangles = 0;
	size_t mesh_vertices = 0;
	size_t total_triangles = 0;
	size_t total_instances = 0;
	size_t total_draws = 0;

	for (size_t i = 0; i < meshes.size(); ++i)
	{
		const Mesh& mesh = meshes[i];

		size_t triangles = mesh.type == cgltf_primitive_type_triangles ? mesh.indices.size() / 3 : 0;

		mesh_triangles += triangles;
		mesh_vertices += mesh.streams.empty() ? 0 : mesh.streams[0].data.size();

		size_t instances = std::max(size_t(1), mesh.nodes.size() + mesh.instances.size());

		total_triangles += triangles * instances;
		total_instances += instances;
		total_draws += std::max(size_t(1), mesh.nodes.size());
	}

	printf("%s: %d mesh primitives (%d triangles, %d vertices); %d draw calls (%d instances, %lld triangles)\n", name,
	    int(meshes.size()), int(mesh_triangles), int(mesh_vertices),
	    int(total_draws), int(total_instances), (long long)total_triangles);
}

static void printSceneStats(const std::vector<BufferView>& views, const std::vector<Mesh>& meshes, size_t node_offset, size_t mesh_offset, size_t material_offset, size_t json_size, size_t bin_size)
{
	size_t bytes[BufferView::Kind_Count] = {};

	for (size_t i = 0; i < views.size(); ++i)
	{
		const BufferView& view = views[i];
		bytes[view.kind] += view.bytes;
	}

	printf("output: %d nodes, %d meshes (%d primitives), %d materials\n", int(node_offset), int(mesh_offset), int(meshes.size()), int(material_offset));
	printf("output: JSON %d bytes, buffers %d bytes\n", int(json_size), int(bin_size));
	printf("output: buffers: vertex %d bytes, index %d bytes, skin %d bytes, time %d bytes, keyframe %d bytes, instance %d bytes, image %d bytes, splat %d bytes\n",
	    int(bytes[BufferView::Kind_Vertex]), int(bytes[BufferView::Kind_Index]), int(bytes[BufferView::Kind_Skin]),
	    int(bytes[BufferView::Kind_Time]), int(bytes[BufferView::Kind_Keyframe]), int(bytes[BufferView::Kind_Instance]),
	    int(bytes[BufferView::Kind_Image]), int(bytes[BufferView::Kind_Splat]));
}

static void printAttributeStats(const std::vector<BufferView>& views, BufferView::Kind kind, const char* name)
{
	for (size_t i = 0; i < views.size(); ++i)
	{
		const BufferView& view = views[i];

		if (view.kind != kind)
			continue;

		const char* variant = "unknown";

		switch (kind)
		{
		case BufferView::Kind_Vertex:
			variant = attributeType(cgltf_attribute_type(view.variant));
			break;

		case BufferView::Kind_Index:
			variant = "index";
			break;

		case BufferView::Kind_Keyframe:
		case BufferView::Kind_Instance:
			variant = animationPath(cgltf_animation_path_type(view.variant));
			break;

		case BufferView::Kind_Splat:
			variant = splatAttributeType(view.variant);
			break;

		default:;
		}

		size_t count = view.data.size() / view.stride;

		if (kind == BufferView::Kind_Splat && strncmp(variant, "SH_DEGREE_", 10) == 0)
			count /= 1 + (atoi(variant + 10) * 2); // 1, 3, 5, 7 vectors per degree

		if (view.compression == BufferView::Compression_None)
			printf("stats: %s %s: %d bytes (%.1f bits)\n",
			    name, variant, int(view.bytes), double(view.bytes) / double(count) * 8);
		else
			printf("stats: %s %s: compressed %d bytes (%.1f bits), raw %d bytes (%d bits)\n",
			    name, variant,
			    int(view.bytes), double(view.bytes) / double(count) * 8,
			    int(view.data.size()), int(view.data.size() * 8 / count));
	}
}

static void printImageStats(const std::vector<BufferView>& views, TextureKind kind, const char* name)
{
	size_t bytes = 0;
	size_t count = 0;

	for (size_t i = 0; i < views.size(); ++i)
	{
		const BufferView& view = views[i];

		if (view.kind != BufferView::Kind_Image)
			continue;

		if (view.variant != -1 - kind)
			continue;

		count += 1;
		bytes += view.data.size();
	}

	if (count)
		printf("stats: image %s: %d bytes in %d images\n", name, int(bytes), int(count));
}

static bool printReport(const char* path, const std::vector<BufferView>& views, const std::vector<Mesh>& meshes, size_t node_count, size_t mesh_count, size_t texture_count, size_t material_count, size_t animation_count, size_t json_size, size_t bin_size)
{
	size_t bytes[BufferView::Kind_Count] = {};

	for (size_t i = 0; i < views.size(); ++i)
	{
		const BufferView& view = views[i];
		bytes[view.kind] += view.bytes;
	}

	size_t total_triangles = 0;
	size_t total_instances = 0;
	size_t total_draws = 0;

	for (size_t i = 0; i < meshes.size(); ++i)
	{
		const Mesh& mesh = meshes[i];

		size_t triangles = mesh.type == cgltf_primitive_type_triangles ? mesh.indices.size() / 3 : 0;
		size_t instances = std::max(size_t(1), mesh.nodes.size() + mesh.instances.size());

		total_triangles += triangles * instances;
		total_instances += instances;
		total_draws += std::max(size_t(1), mesh.nodes.size());
	}

	// copycd:: windows에서 컴파일에러나서.
	FILE* out = NULL;
#ifdef _WIN32
	fopen_s(&out, path, "wb");
#else
	out = fopen(path, "wb");
#endif
	if (!out)
		return false;

	fprintf(out, "{\n");
	// copycd::.add
	fprintf(out, "\t\"generator\": \"heliosen.gltfpack %s\",\n", getVersion().c_str());
	fprintf(out, "\t\"scene\": {\n");
	fprintf(out, "\t\t\"nodeCount\": %d,\n", int(node_count));
	fprintf(out, "\t\t\"meshCount\": %d,\n", int(mesh_count));
	fprintf(out, "\t\t\"materialCount\": %d,\n", int(material_count));
	fprintf(out, "\t\t\"textureCount\": %d,\n", int(texture_count));
	fprintf(out, "\t\t\"animationCount\": %d\n", int(animation_count));
	fprintf(out, "\t},\n");
	fprintf(out, "\t\"render\": {\n");
	fprintf(out, "\t\t\"drawCount\": %d,\n", int(total_draws));
	fprintf(out, "\t\t\"instanceCount\": %d,\n", int(total_instances));
	fprintf(out, "\t\t\"triangleCount\": %lld\n", (long long)total_triangles);
	fprintf(out, "\t},\n");
	fprintf(out, "\t\"data\": {\n");
	fprintf(out, "\t\t\"json\": %d,\n", int(json_size));
	fprintf(out, "\t\t\"binary\": %d,\n", int(bin_size));
	fprintf(out, "\t\t\"buffers\": {\n");
	fprintf(out, "\t\t\t\"vertex\": %d,\n", int(bytes[BufferView::Kind_Vertex]));
	fprintf(out, "\t\t\t\"index\": %d,\n", int(bytes[BufferView::Kind_Index]));
	fprintf(out, "\t\t\t\"animation\": %d,\n", int(bytes[BufferView::Kind_Time] + bytes[BufferView::Kind_Keyframe]));
	fprintf(out, "\t\t\t\"transform\": %d,\n", int(bytes[BufferView::Kind_Skin] + bytes[BufferView::Kind_Instance]));
	fprintf(out, "\t\t\t\"image\": %d\n", int(bytes[BufferView::Kind_Image]));
	fprintf(out, "\t\t}\n");
	fprintf(out, "\t}\n");
	fprintf(out, "}\n");

	int rc = fclose(out);
	return rc == 0;
}

static bool canTransformMesh(const Mesh& mesh)
{
	// volume thickness is specified in mesh coordinate space; to avoid modifying materials we prohibit transforming meshes with volume materials
	if (mesh.material && mesh.material->has_volume && mesh.material->volume.thickness_factor > 0.f)
		return false;

	return true;
}

static void detachMesh(Mesh& mesh, cgltf_data* data, const std::vector<NodeInfo>& nodes, const Settings& settings)
{
	// mesh is already instanced, skip
	if (!mesh.instances.empty())
		return;

	// mesh is already world space, skip
	if (mesh.nodes.empty())
		return;

	// note: when -kn is specified, we keep mesh-node attachment so that named nodes can be transformed
	if (settings.keep_nodes)
		return;

	// we keep skinned meshes or meshes with morph targets as is
	// in theory we could transform both, but in practice transforming morph target meshes is more involved,
	// and reparenting skinned meshes leads to incorrect bounding box generated in three.js
	if (mesh.skin || mesh.targets)
		return;

	bool any_animated = false;
	for (size_t j = 0; j < mesh.nodes.size(); ++j)
		any_animated |= nodes[mesh.nodes[j] - data->nodes].animated;

	// animated meshes will be anchored to the same node that they used to be in to retain the animation
	if (any_animated)
		return;

	int scene = nodes[mesh.nodes[0] - data->nodes].scene;
	bool any_other_scene = false;
	for (size_t j = 0; j < mesh.nodes.size(); ++j)
		any_other_scene |= scene != nodes[mesh.nodes[j] - data->nodes].scene;

	// we only merge instances when all nodes have a single consistent scene
	if (scene < 0 || any_other_scene)
		return;

	// we only merge multiple instances together if requested
	// this often makes the scenes faster to render by reducing the draw call count, but can result in larger files
	if (mesh.nodes.size() > 1 && !settings.mesh_merge && !settings.mesh_instancing)
		return;

	// mesh has duplicate geometry; detaching it would increase the size due to unique world-space transforms
	if (mesh.nodes.size() == 1 && mesh.geometry_duplicate && !settings.mesh_merge)
		return;

	// prefer instancing if possible, use merging otherwise
	if (mesh.nodes.size() > 1 && settings.mesh_instancing)
	{
		mesh.instances.resize(mesh.nodes.size());

		for (size_t j = 0; j < mesh.nodes.size(); ++j)
		{
			Instance& obj = mesh.instances[j];

			cgltf_node_transform_world(mesh.nodes[j], obj.transform);
			obj.color[0] = obj.color[1] = obj.color[2] = obj.color[3] = 1.0f;
		}

		mesh.nodes.clear();
		mesh.scene = scene;
	}
	else if (canTransformMesh(mesh))
	{
		mergeMeshInstances(mesh);

		assert(mesh.nodes.empty());
		mesh.scene = scene;
	}
}

static bool isExtensionSupported(const ExtensionInfo* extensions, size_t count, const char* name)
{
	for (size_t i = 0; i < count; ++i)
		if (strcmp(extensions[i].name, name) == 0)
			return true;

	return false;
}

namespace std
{
template <>
struct hash<std::pair<uint64_t, uint64_t> >
{
	size_t operator()(const std::pair<uint64_t, uint64_t>& x) const
	{
		return std::hash<uint64_t>()(x.first ^ x.second);
	}
};
} // namespace std

struct PrimitiveCacheEntry
{
	size_t offset;
	size_t size;
	QuantizationTexture qt;
};

static bool sameQuantization(const QuantizationTexture& lhs, const QuantizationTexture& rhs, const Settings& settings)
{
	if (!settings.quantize || settings.tex_float)
		return true;

	return lhs.offset[0] == rhs.offset[0] && lhs.offset[1] == rhs.offset[1] &&
	       lhs.scale[0] == rhs.scale[0] && lhs.scale[1] == rhs.scale[1] &&
	       lhs.bits == rhs.bits && lhs.normalized == rhs.normalized;
}

// copycd:: 곡면 부재를 놓는 노드에는 메시가 없고 면만 쓰는 재질도 있어서, 표시해 두지 않으면 안 쓰는 것으로 보고 지움
static void markNeededSurfaces(cgltf_data* data, std::vector<NodeInfo>& nodes, std::vector<MaterialInfo>& materials, const Surfaces& surfaces)
{
	if (!surfaces.json)
		return;

	for (size_t i = 0; i < data->nodes_count; ++i)
	{
		nodes[i].solid = findExtension(data->nodes[i].extensions, data->nodes[i].extensions_count, "EXT_parametric_surfaces");
		nodes[i].keep |= nodes[i].solid != NULL;
	}

	for (size_t i = 0; i < surfaces.refs.size(); ++i)
		if (surfaces.refs[i].material)
			materials[surfaces.refs[i].index].keep = true;
}

static size_t process(cgltf_data* data, const char* input_path, const char* output_path, const char* report_path, std::vector<Mesh>& meshes, std::vector<Animation>& animations, const Settings& settings, std::string& json, std::string& bin, std::string& fallback, size_t& fallback_size, const char* meshopt_ext, const Metadata& metadata, const Surfaces& surfaces)
{
	if (settings.verbose)
	{
		printf("input: %d nodes, %d meshes (%d primitives), %d materials, %d skins, %d animations, %d images\n",
		    int(data->nodes_count), int(data->meshes_count), int(meshes.size()), int(data->materials_count), int(data->skins_count), int(animations.size()), int(data->images_count));
		printMeshStats(meshes, "input");
	}

	for (size_t i = 0; i < animations.size(); ++i)
		processAnimation(animations[i], settings);

	std::vector<NodeInfo> nodes(data->nodes_count);

	markScenes(data, nodes);
	markAnimated(data, nodes, animations);

	mergeMeshMaterials(data, meshes, settings);
	if (settings.mesh_dedup)
		dedupMeshes(meshes, settings);

	for (size_t i = 0; i < meshes.size(); ++i)
		detachMesh(meshes[i], data, nodes, settings);

	// material information is required for mesh and image processing
	std::vector<MaterialInfo> materials(data->materials_count);
	std::vector<TextureInfo> textures(data->textures_count);
	std::vector<ImageInfo> images(data->images_count);

	// mark materials that need to keep blending due to mesh vertex colors
	for (size_t i = 0; i < meshes.size(); ++i)
	{
		Mesh& mesh = meshes[i];

		// skip hasAlpha check unless it's required
		if ((((mesh.material && mesh.material->alpha_mode != cgltf_alpha_mode_opaque) || mesh.variants.size()) && hasVertexAlpha(mesh)) || hasInstanceAlpha(mesh.instances))
		{
			if (mesh.material)
				materials[mesh.material - data->materials].mesh_alpha = true;

			for (size_t j = 0; j < mesh.variants.size(); ++j)
				materials[mesh.variants[j].material - data->materials].mesh_alpha = true;
		}
	}

	analyzeMaterials(data, materials, textures, images);

	mergeTextures(data, textures);

	optimizeMaterials(data, materials, images, input_path);

	// streams need to be filtered before mesh merging (or processing) to make sure we can merge meshes with redundant streams
	for (size_t i = 0; i < meshes.size(); ++i)
	{
		Mesh& mesh = meshes[i];
		MaterialInfo mi = mesh.material ? materials[mesh.material - data->materials] : MaterialInfo();

		// merge material requirements across all variants
		for (size_t j = 0; j < mesh.variants.size(); ++j)
		{
			MaterialInfo vi = materials[mesh.variants[j].material - data->materials];

			mi.needs_tangents |= vi.needs_tangents;
			mi.texture_set_mask |= vi.texture_set_mask;
			mi.unlit &= vi.unlit;
		}

		if (!settings.keep_attributes)
			filterStreams(mesh, mi);

		if (settings.mesh_normals && (!mi.unlit || settings.keep_attributes))
			generateNormals(mesh, settings.normals_crease);

		if (settings.mesh_tangents && (mi.needs_tangents || settings.keep_attributes))
			generateTangents(mesh);
	}

	mergeMeshes(meshes, settings);
	filterEmptyMeshes(meshes);

	markNeededNodes(data, nodes, meshes, animations, settings);
	markNeededMaterials(data, materials, meshes, settings);
	markNeededSurfaces(data, nodes, materials, surfaces);

	if (settings.simplify_ratio < 1)
		computeMeshQuality(meshes);

	for (size_t i = 0; i < meshes.size(); ++i)
	{
		Mesh& mesh = meshes[i];

		if (mesh.splats)
			processSplatMesh(mesh, settings);
		else
			processMesh(mesh, settings);

		if (mesh.geometry_duplicate)
			hashMesh(mesh);
	}

	filterEmptyMeshes(meshes); // some meshes may become empty after processing

	QuantizationPosition qp = prepareQuantizationPosition(meshes, settings);

	std::vector<QuantizationTexture> qt_materials(materials.size());
	std::vector<size_t> qt_meshes(meshes.size(), size_t(-1));
	prepareQuantizationTexture(data, qt_materials, qt_meshes, meshes, settings);

	QuantizationTexture qt_dummy = {};
	qt_dummy.bits = settings.tex_bits;

	std::string json_images;
	std::string json_samplers;
	std::string json_textures;
	std::string json_materials;
	std::string json_accessors;
	std::string json_meshes;
	std::string json_nodes;
	std::string json_skins;
	std::vector<std::string> json_roots(data->scenes_count);
	std::string json_animations;
	std::string json_cameras;
	std::string json_extensions;

	std::vector<BufferView> views;

	bool ext_pbr_specular_glossiness = false;
	bool ext_clearcoat = false;
	bool ext_transmission = false;
	bool ext_ior = false;
	bool ext_specular = false;
	bool ext_sheen = false;
	bool ext_volume = false;
	bool ext_emissive_strength = false;
	bool ext_iridescence = false;
	bool ext_anisotropy = false;
	bool ext_dispersion = false;
	bool ext_diffuse_transmission = false;
	bool ext_unlit = false;
	bool ext_instancing = false;
	bool ext_texture_transform = false;
	bool ext_texture_basisu = false;
	bool ext_texture_webp = false;
	bool ext_splatting = false;
	bool ext_quantization = false;
	bool ext_mesh_features = false; // copycd::

	size_t accr_offset = 0;
	size_t node_offset = 0;
	size_t mesh_offset = 0;
	size_t texture_offset = 0;
	size_t material_offset = 0;

	// copycd:: KTX2 images carry their own mip chain, but Cesium only samples it when minFilter is a mipmap filter
	//          (undefined minFilter is treated as LINEAR there), so non-mipmap filters of samplers used by KTX2 textures are
	//          promoted to LINEAR_MIPMAP_LINEAR. textures without a sampler get an extra one appended after the input samplers.
	std::vector<bool> sampler_mips(data->samplers_count);
	std::vector<bool> texture_mips(data->textures_count);
	bool extra_mips_sampler = false;

	for (size_t i = 0; i < data->textures_count; ++i)
	{
		const cgltf_texture& texture = data->textures[i];

		if (!textures[i].keep || !texture.image)
			continue;

		TextureMode mode = settings.texture_mode[images[texture.image - data->images].kind];

		if (mode != TextureMode_ETC1S && mode != TextureMode_UASTC)
			continue;

		texture_mips[i] = true;

		if (texture.sampler)
			sampler_mips[texture.sampler - data->samplers] = true;
		else
			extra_mips_sampler = true;
	}

	for (size_t i = 0; i < data->samplers_count; ++i)
	{
		const cgltf_sampler& sampler = data->samplers[i];

		comma(json_samplers);
		append(json_samplers, "{");
		writeSampler(json_samplers, sampler);
		append(json_samplers, "}");
	}

	std::vector<std::string> encoded_images(data->images_count);

#ifdef WITH_BASISU
	if (data->images_count && settings.texture_ktx2)
		encodeImagesBasis(encoded_images.data(), data, images, input_path, settings);
#endif

#ifdef WITH_LIBWEBP
	if (data->images_count && settings.texture_webp)
		encodeImagesWebP(encoded_images.data(), data, images, input_path, settings);
#endif

	for (size_t i = 0; i < data->images_count; ++i)
	{
		const cgltf_image& image = data->images[i];

		std::string* encoded = !encoded_images[i].empty() ? &encoded_images[i] : NULL;

		comma(json_images);
		append(json_images, "{");
		writeImage(json_images, views, image, images[i], encoded, i, input_path, output_path, settings);
		append(json_images, "}");

		if (encoded)
			*encoded = std::string(); // reclaim memory early
	}

	for (size_t i = 0; i < data->textures_count; ++i)
	{
		const cgltf_texture& texture = data->textures[i];

		if (!textures[i].keep)
			continue;

		comma(json_textures);
		append(json_textures, "{");

		// copycd:: points at the extra sampler added above
		if (texture_mips[i] && !texture.sampler)
		{
			append(json_textures, "\"sampler\":");
			append(json_textures, data->samplers_count);
		}

		writeTexture(json_textures, texture, texture.image ? &images[texture.image - data->images] : NULL, data, settings);
		append(json_textures, "}");

		assert(textures[i].remap == int(texture_offset));
		texture_offset++;
		ext_texture_basisu = ext_texture_basisu || texture.has_basisu;
		ext_texture_webp = ext_texture_webp || texture.has_webp;
	}

	for (size_t i = 0; i < data->materials_count; ++i)
	{
		MaterialInfo& mi = materials[i];

		if (!mi.keep)
			continue;

		const cgltf_material& material = data->materials[i];

		comma(json_materials);
		append(json_materials, "{");
		writeMaterial(json_materials, data, material, settings.quantize && !settings.pos_float ? &qp : NULL, settings.quantize && !settings.tex_float ? &qt_materials[i] : NULL, textures);
		if (settings.keep_extras)
			writeExtras(json_materials, material.extras);
		append(json_materials, "}");

		mi.remap = int(material_offset);
		material_offset++;

		ext_pbr_specular_glossiness = ext_pbr_specular_glossiness || material.has_pbr_specular_glossiness;
		ext_clearcoat = ext_clearcoat || material.has_clearcoat;
		ext_transmission = ext_transmission || material.has_transmission;
		ext_ior = ext_ior || material.has_ior;
		ext_specular = ext_specular || material.has_specular;
		ext_sheen = ext_sheen || material.has_sheen;
		ext_volume = ext_volume || material.has_volume;
		ext_emissive_strength = ext_emissive_strength || material.has_emissive_strength;
		ext_iridescence = ext_iridescence || material.has_iridescence;
		ext_diffuse_transmission = ext_diffuse_transmission || material.has_diffuse_transmission;
		ext_anisotropy = ext_anisotropy || material.has_anisotropy;
		ext_dispersion = ext_dispersion || material.has_dispersion;
		ext_unlit = ext_unlit || material.unlit;
		ext_texture_transform = ext_texture_transform || mi.uses_texture_transform;
	}

	std::unordered_map<std::pair<uint64_t, uint64_t>, PrimitiveCacheEntry> primitive_cache;

	for (size_t i = 0; i < meshes.size(); ++i)
	{
		const Mesh& mesh = meshes[i];

		comma(json_meshes);
		append(json_meshes, "{\"primitives\":[");

		size_t pi = i;
		for (; pi < meshes.size(); ++pi)
		{
			const Mesh& prim = meshes[pi];

			if (prim.scene != mesh.scene || prim.skin != mesh.skin || prim.targets != mesh.targets)
				break;

			if (pi > i && (mesh.instances.size() || prim.instances.size()))
				break;

			if (!compareMeshNodes(mesh, prim))
				break;

			if (!compareMeshTargets(mesh, prim))
				break;

			const QuantizationTexture& qt = qt_meshes[pi] == size_t(-1) ? qt_dummy : qt_materials[qt_meshes[pi]];

			comma(json_meshes);

			if (prim.splats)
			{
				writeMeshSplats(json_meshes, views, json_accessors, accr_offset, prim, qp, settings);
				ext_splatting = true;
			}
			else if (prim.geometry_duplicate)
			{
				PrimitiveCacheEntry& entry = primitive_cache[std::make_pair(prim.geometry_hash[0], prim.geometry_hash[1])];

				if (entry.size && sameQuantization(entry.qt, qt, settings))
				{
					// reuse previously written accessors
					json_meshes.append(json_meshes, entry.offset, entry.size);
				}
				else
				{
					entry.offset = json_meshes.size();
					writeMeshGeometry(json_meshes, views, json_accessors, accr_offset, prim, qp, qt, settings);
					ext_quantization = true;
					entry.size = json_meshes.size() - entry.offset;
					entry.qt = qt;
				}
			}
			else
			{
				writeMeshGeometry(json_meshes, views, json_accessors, accr_offset, prim, qp, qt, settings);
				ext_quantization = true;
			}

			if (prim.material)
			{
				MaterialInfo& mi = materials[prim.material - data->materials];

				assert(mi.keep);
				append(json_meshes, ",\"material\":");
				append(json_meshes, size_t(mi.remap));
			}

			// copycd:: EXT_mesh_features(-kf)와 같은 extensions 안에 써야 해서, 여닫는 괄호를 밖으로 뺌
			if (prim.variants.size() || prim.features)
				append(json_meshes, ",\"extensions\":{");

			if (prim.variants.size())
			{
				append(json_meshes, "\"KHR_materials_variants\":{\"mappings\":[");

				for (size_t j = 0; j < prim.variants.size(); ++j)
				{
					const cgltf_material_mapping& variant = prim.variants[j];
					MaterialInfo& mi = materials[variant.material - data->materials];

					assert(mi.keep);
					comma(json_meshes);
					append(json_meshes, "{\"material\":");
					append(json_meshes, size_t(mi.remap));
					append(json_meshes, ",\"variants\":[");
					append(json_meshes, size_t(variant.variant));
					append(json_meshes, "]}");
				}

				append(json_meshes, "]}");
			}

			if (prim.features)
			{
				comma(json_meshes);
				append(json_meshes, "\"EXT_mesh_features\":");
				appendJson(json_meshes, prim.features);
				ext_mesh_features = true;
			}

			if (prim.variants.size() || prim.features)
				append(json_meshes, "}");

			if (settings.keep_extras)
				writeExtras(json_meshes, prim.extras);

			append(json_meshes, "}");
		}

		append(json_meshes, "]");

		if (mesh.target_weights.size())
		{
			append(json_meshes, ",\"weights\":");
			append(json_meshes, mesh.target_weights.data(), mesh.target_weights.size());
		}

		if (mesh.target_names.size())
		{
			append(json_meshes, ",\"extras\":{\"targetNames\":[");
			for (size_t j = 0; j < mesh.target_names.size(); ++j)
			{
				comma(json_meshes);
				append(json_meshes, "\"");
				append(json_meshes, mesh.target_names[j]);
				append(json_meshes, "\"");
			}
			append(json_meshes, "]}");
		}

		append(json_meshes, "}");

		if (mesh.nodes.size())
		{
			for (size_t j = 0; j < mesh.nodes.size(); ++j)
			{
				NodeInfo& ni = nodes[mesh.nodes[j] - data->nodes];
				assert(ni.keep);

				// if we don't use position quantization, prefer attaching the mesh to its node directly
				if (!ni.has_mesh && (!settings.quantize || settings.pos_float || (qp.offset[0] == 0.f && qp.offset[1] == 0.f && qp.offset[2] == 0 && qp.node_scale == 1.f)))
				{
					ni.has_mesh = true;
					ni.mesh_index = mesh_offset;
					ni.mesh_skin = mesh.skin;
				}
				else
				{
					ni.mesh_nodes.push_back(node_offset);

					writeMeshNode(json_nodes, mesh_offset, mesh.nodes[j], mesh.skin, data, settings.quantize && !settings.pos_float ? &qp : NULL);

					node_offset++;
				}
			}
		}

		if (mesh.instances.size())
		{
			assert(mesh.scene >= 0);
			comma(json_roots[mesh.scene]);
			append(json_roots[mesh.scene], node_offset);

			bool has_color = false;
			for (const Instance& instance : mesh.instances)
				has_color |= (instance.color[0] != 1.f || instance.color[1] != 1.f || instance.color[2] != 1.f || instance.color[3] != 1.f);

			size_t instance_accr = writeInstances(views, json_accessors, accr_offset, mesh.instances, qp, has_color, settings);

			assert(!mesh.skin);
			writeMeshNodeInstanced(json_nodes, mesh_offset, instance_accr, has_color);

			node_offset++;
		}

		if (mesh.nodes.empty() && mesh.instances.empty())
		{
			assert(mesh.scene >= 0);
			comma(json_roots[mesh.scene]);
			append(json_roots[mesh.scene], node_offset);

			writeMeshNode(json_nodes, mesh_offset, NULL, mesh.skin, data, settings.quantize && !settings.pos_float ? &qp : NULL);

			node_offset++;
		}

		mesh_offset++;
		ext_instancing = ext_instancing || !mesh.instances.empty();

		// skip all meshes that we've written in this iteration
		assert(pi > i);
		i = pi - 1;
	}

	remapNodes(data, nodes, node_offset);

	for (size_t i = 0; i < data->nodes_count; ++i)
	{
		NodeInfo& ni = nodes[i];

		if (!ni.keep)
			continue;

		const cgltf_node& node = data->nodes[i];

		comma(json_nodes);
		append(json_nodes, "{");
		writeNode(json_nodes, node, nodes, data);
		if (settings.keep_extras)
			writeExtras(json_nodes, node.extras);
		append(json_nodes, "}");
	}

	for (size_t i = 0; i < data->scenes_count; ++i)
	{
		for (size_t j = 0; j < data->scenes[i].nodes_count; ++j)
		{
			NodeInfo& ni = nodes[data->scenes[i].nodes[j] - data->nodes];

			if (ni.keep)
			{
				comma(json_roots[i]);
				append(json_roots[i], size_t(ni.remap));
			}
		}
	}

	for (size_t i = 0; i < data->skins_count; ++i)
	{
		const cgltf_skin& skin = data->skins[i];

		size_t matrix_accr = writeJointBindMatrices(views, json_accessors, accr_offset, skin, qp, settings);

		writeSkin(json_skins, skin, matrix_accr, nodes, data);
	}

	for (size_t i = 0; i < animations.size(); ++i)
	{
		const Animation& animation = animations[i];

		writeAnimation(json_animations, views, json_accessors, accr_offset, animation, i, data, nodes, settings);
	}

	// copycd::
	if (surfaces.json)
	{
		size_t surface_accr = writeSurfaceBuffers(views, json_accessors, accr_offset, surfaces);

		writeSurfaces(json_extensions, surfaces, surface_accr, materials);
	}

	for (size_t i = 0; i < data->cameras_count; ++i)
	{
		const cgltf_camera& camera = data->cameras[i];

		writeCamera(json_cameras, camera);
	}

	if (data->lights_count > 0)
	{
		comma(json_extensions);
		append(json_extensions, "\"KHR_lights_punctual\":{\"lights\":[");

		for (size_t i = 0; i < data->lights_count; ++i)
		{
			const cgltf_light& light = data->lights[i];

			writeLight(json_extensions, light);
		}

		append(json_extensions, "]}");
	}

	if (data->variants_count > 0)
	{
		comma(json_extensions);
		append(json_extensions, "\"KHR_materials_variants\":{\"variants\":[");

		for (size_t i = 0; i < data->variants_count; ++i)
		{
			const cgltf_material_variant& variant = data->variants[i];

			comma(json_extensions);
			append(json_extensions, "{\"name\":\"");
			append(json_extensions, variant.name);
			append(json_extensions, "\"}");
		}

		append(json_extensions, "]}");
	}

	append(json, "\"asset\":{");
	// copycd::
	append(json, "\"version\":\"2.0\",\"generator\":\"heliosen.gltfpack ");
	append(json, getVersion());
	append(json, "\"");
	writeExtras(json, data->asset.extras);
	append(json, "}");

	const ExtensionInfo extensions[] = {
	    {"KHR_mesh_quantization", settings.quantize && ext_quantization, true},
	    {meshopt_ext, settings.compress, !settings.fallback},
	    {"KHR_texture_transform", (settings.quantize && !settings.tex_float && !json_textures.empty()) || ext_texture_transform, false},
	    {"KHR_materials_pbrSpecularGlossiness", ext_pbr_specular_glossiness, false},
	    {"KHR_materials_clearcoat", ext_clearcoat, false},
	    {"KHR_materials_transmission", ext_transmission, false},
	    {"KHR_materials_ior", ext_ior, false},
	    {"KHR_materials_specular", ext_specular, false},
	    {"KHR_materials_sheen", ext_sheen, false},
	    {"KHR_materials_volume", ext_volume, false},
	    {"KHR_materials_emissive_strength", ext_emissive_strength, false},
	    {"KHR_materials_iridescence", ext_iridescence, false},
	    {"KHR_materials_anisotropy", ext_anisotropy, false},
	    {"KHR_materials_dispersion", ext_dispersion, false},
	    {"KHR_materials_diffuse_transmission", ext_diffuse_transmission, false},
	    {"KHR_materials_unlit", ext_unlit, false},
	    {"KHR_materials_variants", data->variants_count > 0, false},
	    {"KHR_lights_punctual", data->lights_count > 0, false},
	    {"KHR_texture_basisu", (!json_textures.empty() && settings.texture_ktx2) || ext_texture_basisu, true},
	    {"KHR_gaussian_splatting", ext_splatting, true},
	    {"EXT_texture_webp", (!json_textures.empty() && settings.texture_webp) || ext_texture_webp, true},
	    {"EXT_mesh_gpu_instancing", ext_instancing, true},
	    // copycd:: -kf, 곡면 표시(ccdCurve)
	    {"EXT_mesh_features", ext_mesh_features, false},
	    {"EXT_structural_metadata", !metadata.json.empty(), false},
	    // copycd:: 메시가 있어 이 확장을 모르는 뷰어도 그릴 수 있으므로, 원본이 필수라고 했어도 필수로 적지 않음
	    {"EXT_parametric_surfaces", surfaces.json != NULL, false},
	};

	for (size_t i = 0; i < data->extensions_required_count; ++i)
	{
		const char* ext = data->extensions_required[i];

		// copycd:: -kf 가 없으면 위 표에 있어도 쓰지 않고 버리므로 알려야 함
		bool dropped = !settings.keep_features && (strcmp(ext, "EXT_mesh_features") == 0 || strcmp(ext, "EXT_structural_metadata") == 0);

		if (dropped || (!isExtensionSupported(extensions, sizeof(extensions) / sizeof(extensions[0]), ext) && strstr(ext, "_meshopt_compression") == NULL))
			fprintf(stderr, "Warning: required extension %s is not supported and will be skipped\n", ext);
	}

	writeExtensions(json, extensions, sizeof(extensions) / sizeof(extensions[0]));

	// buffers[] array to be inserted by the caller
	size_t bufferspec_pos = json.size();

	std::string json_views;
	finalizeBufferViews(json_views, views, bin, settings.fallback ? &fallback : NULL, fallback_size, meshopt_ext, settings.compresskhr ? (settings.compressmore ? 3 : 2) : 0);

	// copycd:: 속성 표의 bufferView 는 맨 뒤에 붙임. 그래서 첫 번호가 views.size() 임
	if (!metadata.json.empty())
	{
		writeMetadata(json_extensions, metadata, views.size());
		writeMetadataViews(json_views, bin, metadata);
	}

	writeArray(json, "bufferViews", json_views);
	writeArray(json, "accessors", json_accessors);
	writeArray(json, "samplers", json_samplers);
	writeArray(json, "images", json_images);
	writeArray(json, "textures", json_textures);
	writeArray(json, "materials", json_materials);
	writeArray(json, "meshes", json_meshes);
	writeArray(json, "skins", json_skins);
	writeArray(json, "animations", json_animations);
	writeArray(json, "nodes", json_nodes);

	if (!json_roots.empty())
	{
		append(json, ",\"scenes\":[");

		for (size_t i = 0; i < data->scenes_count; ++i)
			writeScene(json, data->scenes[i], json_roots[i], settings);

		append(json, "]");
	}

	writeArray(json, "cameras", json_cameras);

	if (data->scene)
	{
		append(json, ",\"scene\":");
		append(json, size_t(data->scene - data->scenes));
	}

	if (!json_extensions.empty())
	{
		append(json, ",\"extensions\":{");
		append(json, json_extensions);
		append(json, "}");
	}

	if (settings.verbose)
	{
		printMeshStats(meshes, "output");
		printSceneStats(views, meshes, node_offset, mesh_offset, material_offset, json.size(), bin.size());
	}

	if (settings.verbose > 1)
	{
		printAttributeStats(views, BufferView::Kind_Vertex, "vertex");
		printAttributeStats(views, BufferView::Kind_Index, "index");
		printAttributeStats(views, BufferView::Kind_Keyframe, "keyframe");
		printAttributeStats(views, BufferView::Kind_Instance, "instance");
		printAttributeStats(views, BufferView::Kind_Splat, "splat");

		printImageStats(views, TextureKind_Generic, "generic");
		printImageStats(views, TextureKind_Color, "color");
		printImageStats(views, TextureKind_Normal, "normal");
		printImageStats(views, TextureKind_Attrib, "attrib");
	}

	if (report_path)
	{
		if (!printReport(report_path, views, meshes, node_offset, mesh_offset, texture_offset, material_offset, animations.size(), json.size(), bin.size()))
		{
			fprintf(stderr, "Warning: cannot save report to %s\n", report_path);
		}
	}

	return bufferspec_pos;
}

static void writeU32(FILE* out, uint32_t data)
{
	fwrite(&data, 4, 1, out);
}

static const char* getBaseName(const char* path)
{
	const char* slash = strrchr(path, '/');
	const char* backslash = strrchr(path, '\\');

	const char* rs = slash ? slash + 1 : path;
	const char* bs = backslash ? backslash + 1 : path;

	return std::max(rs, bs);
}

static std::string getBufferSpec(const char* bin_path, size_t bin_size, const char* fallback_path, size_t fallback_size, bool fallback_ref, const char* meshopt_ext)
{
	std::string json;
	append(json, "\"buffers\":[");
	append(json, "{");
	if (bin_path)
	{
		append(json, "\"uri\":\"");
		append(json, bin_path);
		append(json, "\"");
	}
	comma(json);
	append(json, "\"byteLength\":");
	append(json, bin_size);
	append(json, "}");
	if (fallback_ref)
	{
		comma(json);
		append(json, "{");
		if (fallback_path)
		{
			append(json, "\"uri\":\"");
			append(json, fallback_path);
			append(json, "\"");
		}
		comma(json);
		append(json, "\"byteLength\":");
		append(json, fallback_size);
		append(json, ",\"extensions\":{");
		append(json, "\"");
		append(json, meshopt_ext);
		append(json, "\":{");
		append(json, "\"fallback\":true");
		append(json, "}}");
		append(json, "}");
	}
	append(json, "]");

	return json;
}

int gltfpack(const char* input, const char* output, const char* report, Settings settings)
{
	cgltf_data* data = NULL;
	std::vector<Mesh> meshes;
	std::vector<Animation> animations;
	Metadata metadata; // copycd::
	Surfaces surfaces; // copycd::

	std::string iext = getExtension(input);
	std::string oext = output ? getExtension(output) : "";

	if (output)
	{
		if (oext != ".gltf" && oext != ".glb")
		{
			fprintf(stderr, "Error: unsupported output extension '%s' (expected .gltf or .glb)\n", oext.c_str());
			return 4;
		}
	}

	if (iext == ".gltf" || iext == ".glb")
	{
		const char* error = NULL;
		data = parseGltf(input, meshes, animations, &error, &metadata, &surfaces, settings.keep_features);

		if (error)
		{
			fprintf(stderr, "Error loading %s: %s\n", input, error);
			return 2;
		}
	}
	else if (iext == ".obj")
	{
		const char* error = NULL;
		data = parseObj(input, meshes, &error);

		if (!data)
		{
			fprintf(stderr, "Error loading %s: %s\n", input, error);
			return 2;
		}
	}
	else if (iext == ".ply")
	{
		if (settings.fallback)
		{
			fprintf(stderr, "Option -cf can not be used together with Gaussian Splats\n");
			return 2;
		}

		const char* error = NULL;
		data = parseSplats(input, meshes, &error);

		if (!data)
		{
			fprintf(stderr, "Error loading %s: %s\n", input, error);
			return 2;
		}

		fprintf(stderr, "Warning: Gaussian Splatting support is experimental; output structure, compression and quality may change\n");

		// override position storage to -vpf; we can't support any other form of position quantization as position & scale have the same transform
		settings.pos_float = true;

		// override compression to KHR_meshopt_compression for smaller files
		settings.compresskhr = true;
	}
	else
	{
		fprintf(stderr, "Error loading %s: unknown extension (expected .gltf, .glb, .obj or .ply)\n", input);
		return 2;
	}

#ifndef WITH_BASISU
	if (data->images_count && settings.texture_ktx2)
	{
		fprintf(stderr, "Error: gltfpack was built without BasisU support, texture compression is not available\n");
#ifdef __wasi__
		fprintf(stderr, "Note: node.js builds do not support BasisU due to lack of platform features; download a native build from https://github.com/zeux/meshoptimizer/releases\n");
#endif
		return 3;
	}
#endif

#ifndef WITH_LIBWEBP
	if (data->images_count && settings.texture_webp)
	{
		fprintf(stderr, "Error: gltfpack was built without WebP support, texture compression is not available\n");
#ifdef __wasi__
		fprintf(stderr, "Note: node.js builds do not support WebP due to lack of platform features; download a native build from https://github.com/zeux/meshoptimizer/releases\n");
#endif
		return 3;
	}
#endif

	if (oext == ".glb")
	{
		settings.texture_embed = true;
	}

	if (data->images_count && !settings.texture_ref && !settings.texture_embed)
	{
		for (size_t i = 0; i < data->images_count; ++i)
		{
			const char* uri = data->images[i].uri;
			if (!uri || strncmp(uri, "data:", 5) == 0)
				continue;

			for (size_t j = 0; j < i; ++j)
			{
				const char* urj = data->images[j].uri;
				if (!urj || strncmp(urj, "data:", 5) == 0)
					continue;

				if (strcmp(uri, urj) != 0 && strcmp(getBaseName(uri), getBaseName(urj)) == 0)
				{
					fprintf(stderr, "Warning: images %s and %s share the same base name and will overwrite each other\n", uri, urj);
					break;
				}
			}
		}
	}

	const char* meshopt_ext = settings.compresskhr ? "KHR_meshopt_compression" : "EXT_meshopt_compression";

	std::string json, bin, fallback;
	size_t fallback_size = 0;

	json += '{';
	size_t bufferspec_pos = process(data, input, output, report, meshes, animations, settings, json, bin, fallback, fallback_size, meshopt_ext, metadata, surfaces);
	json += '}';

	cgltf_free(data);

	if (!output)
	{
		return 0;
	}

	if (oext == ".gltf")
	{
		std::string binpath = output;
		binpath.replace(binpath.size() - 5, 5, ".bin");

		std::string fbpath = output;
		fbpath.replace(fbpath.size() - 5, 5, ".fallback.bin");

		FILE* outjson = fopen(output, "wb");
		FILE* outbin = fopen(binpath.c_str(), "wb");
		FILE* outfb = settings.fallback ? fopen(fbpath.c_str(), "wb") : NULL;
		if (!outjson || !outbin || (!outfb && settings.fallback))
		{
			fprintf(stderr, "Error saving %s\n", output);
			return 4;
		}

		std::string bufferspec = getBufferSpec(getBaseName(binpath.c_str()), bin.size(), settings.fallback ? getBaseName(fbpath.c_str()) : NULL, fallback_size, settings.compress, meshopt_ext);
		json.insert(bufferspec_pos, "," + bufferspec);

		fwrite(json.c_str(), json.size(), 1, outjson);
		fwrite(bin.c_str(), bin.size(), 1, outbin);

		if (settings.fallback)
			fwrite(fallback.c_str(), fallback.size(), 1, outfb);

		int rc = 0;
		rc |= fclose(outjson);
		rc |= fclose(outbin);
		if (outfb)
			rc |= fclose(outfb);

		if (rc)
		{
			fprintf(stderr, "Error saving %s\n", output);
			return 4;
		}
	}
	else if (oext == ".glb")
	{
		std::string fbpath = output;
		fbpath.replace(fbpath.size() - 4, 4, ".fallback.bin");

		std::string bufferspec = getBufferSpec(NULL, bin.size(), settings.fallback ? getBaseName(fbpath.c_str()) : NULL, fallback_size, settings.compress, meshopt_ext);
		json.insert(bufferspec_pos, "," + bufferspec);

		while (json.size() % 4)
			json.push_back(' ');

		while (bin.size() % 4)
			bin.push_back('\0');

		// GLB header and two chunks with a chunk header
		size_t size = 12 + 8 + json.size() + 8 + bin.size();

		if (size > UINT32_MAX)
		{
			fprintf(stderr, "Error: GLB output cannot exceed 4 GB in size\n");
			return 4;
		}

		FILE* out = fopen(output, "wb");
		FILE* outfb = settings.fallback ? fopen(fbpath.c_str(), "wb") : NULL;
		if (!out || (!outfb && settings.fallback))
		{
			fprintf(stderr, "Error saving %s\n", output);
			return 4;
		}

		writeU32(out, 0x46546C67);
		writeU32(out, 2);
		writeU32(out, uint32_t(size));

		writeU32(out, uint32_t(json.size()));
		writeU32(out, 0x4E4F534A);
		fwrite(json.c_str(), json.size(), 1, out);

		writeU32(out, uint32_t(bin.size()));
		writeU32(out, 0x004E4942);
		fwrite(bin.c_str(), bin.size(), 1, out);

		if (settings.fallback)
			fwrite(fallback.c_str(), fallback.size(), 1, outfb);

		int rc = 0;
		rc |= fclose(out);
		if (outfb)
			rc |= fclose(outfb);

		if (rc)
		{
			fprintf(stderr, "Error saving %s\n", output);
			return 4;
		}
	}
	else
	{
		fprintf(stderr, "Error saving %s: unknown extension (expected .gltf or .glb)\n", output);
		return 4;
	}

	return 0;
}

Settings defaults()
{
	Settings settings = {};
	settings.quantize = true;
	settings.pos_bits = 14;
	settings.tex_bits = 12;
	settings.nrm_bits = 8;
	settings.col_bits = 8;
	settings.trn_bits = 16;
	settings.rot_bits = 12;
	settings.scl_bits = 16;
	settings.anim_freq = 30;
	settings.mesh_dedup = true;
	settings.simplify_ratio = 1.f;
	settings.simplify_error = 1e-2f;

	for (int kind = 0; kind < TextureKind__Count; ++kind)
	{
		settings.texture_mode[kind] = TextureMode_Raw;
		settings.texture_scale[kind] = 1.f;
		settings.texture_quality[kind] = 8;
	}

	settings.splats_dim = 2;

	return settings;
}

template <typename T>
T clamp(T v, T min, T max)
{
	return v < min ? min : (v > max ? max : v);
}

unsigned int textureMask(const char* arg)
{
	unsigned int result = 0;

	while (arg)
	{
		const char* comma = strchr(arg, ',');
		size_t seg = comma ? comma - arg : strlen(arg);

		if (seg == 5 && strncmp(arg, "color", seg) == 0)
			result |= 1 << TextureKind_Color;
		else if (seg == 6 && strncmp(arg, "normal", seg) == 0)
			result |= 1 << TextureKind_Normal;
		else if (seg == 6 && strncmp(arg, "attrib", seg) == 0)
			result |= 1 << TextureKind_Attrib;
		else
			fprintf(stderr, "Warning: unrecognized texture class %.*s\n", int(seg), arg);

		arg = comma ? comma + 1 : NULL;
	}

	return result;
}

template <typename T>
void applySetting(T (&data)[TextureKind__Count], T value, unsigned int mask = ~0u)
{
	for (int kind = 0; kind < TextureKind__Count; ++kind)
		if (mask & (1 << kind))
			data[kind] = value;
}

#ifndef GLTFFUZZ

// copycd:: module name validation
#ifndef _WIN32
#include <dlfcn.h>
#include <unistd.h>
#else
#include <io.h>
#include <windows.h>
#endif

static std::string getModuleBaseName()
{
	std::string name;
#ifndef _WIN32
	Dl_info info;
	if (dladdr((void*)&gltfMain, &info) && info.dli_fname)
	{
		std::string fname = info.dli_fname;
		size_t slash = fname.find_last_of('/');
		name = (slash != std::string::npos) ? fname.substr(slash + 1) : fname;
	}
#else
	char path[MAX_PATH] = {};
	HMODULE hModule = NULL;
	if (GetModuleHandleExA(
		GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		(LPCSTR)&gltfMain, &hModule))
	{
		GetModuleFileNameA(hModule, path, MAX_PATH);
		std::string fname = path;
		size_t slash = fname.find_last_of("\\/");
		name = (slash != std::string::npos) ? fname.substr(slash + 1) : fname;
		std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
	}
#endif
	size_t dot = name.find_last_of('.');
	return (dot != std::string::npos) ? name.substr(0, dot) : name;
}

static bool checkModuleName()
{
#ifndef _WIN32
	return getModuleBaseName() == "libHeliosenGltfpack";
#else
	return getModuleBaseName() == "heliosen.gltfpack";
#endif
}

// copycd:: 폴더 모드(-i 에 폴더를 줌). 그 아래(하위 폴더 포함) .glb 를 모두 찾아 한 프로세스 안에서 여러 스레드로 처리함.
//          3D Tiles 처럼 작은 파일이 수만 개면, 파일마다 gltfpack 을 띄우는 비용(30ms 남짓)이
//          파일 하나를 처리하는 시간(1ms 안팎)보다 훨씬 커서 넣음.
//          결과는 -o 폴더의 같은 상대 경로에 씀. 임시 파일에 다 쓴 뒤 이름을 바꾸므로 -i 와 -o 가 같아도 됨(제자리 처리).
//          gltfpack() 은 전역 상태를 바꾸지 않아 여러 스레드에서 동시에 불러도 됨(텍스처 스레드는 gltfMain 에서 1개로 고정).
//          목록 모드(-i 에 .json 파일을 줌)는 폴더를 뒤지는 대신 json 에 적힌 .glb 만 같은 방법으로 처리함.
//          한 3D Tiles 안에서 타일마다 옵션을 다르게 줄 때(마지막 레벨만 다르게 압축 등) 목록을 나눠 부름.
//          json 은 경로 문자열의 배열이고(["0/0.glb", "1/2.glb"]), 경로는 그 json 파일이 있는 폴더 기준 상대 경로임.
static const char* const kFolderTempSuffix = ".gltfpack-tmp.glb";

// Windows 의 파일 함수는 260자(폴더 만들기는 248자)가 넘는 경로를 못 다룸. 임시 이름은 결과 이름보다 17자 길어서,
// 파일 하나씩 처리할 때는 되던 경로가 폴더·목록 모드에서는 안 될 수 있음. 앞에 "\\?\" 를 붙이면 이 제한이 없음.
// path 는 lexically_normal 을 거친 전체 경로여야 함("\\?\" 뒤에서는 '/' 와 ".." 을 풀어 주지 않음).
static std::filesystem::path longPath(const std::filesystem::path& path)
{
#ifdef _WIN32
	const std::wstring& text = path.native();

	// 보통 길이의 경로는 그대로 둠.
	if (text.size() >= 240 && text.compare(0, 4, L"\\\\?\\") != 0)
	{
		if (text.compare(0, 2, L"\\\\") == 0)
			return std::filesystem::path(L"\\\\?\\UNC" + text.substr(1)); // \\서버\공유 -> \\?\UNC\서버\공유

		return std::filesystem::path(L"\\\\?\\" + text);
	}
#endif
	return path;
}

static bool isConsole(FILE* file)
{
#ifdef _WIN32
	return _isatty(_fileno(file)) != 0;
#else
	return isatty(fileno(file)) != 0;
#endif
}

template <typename String>
static String lowerAscii(String text)
{
	typedef typename String::value_type Char;

	for (size_t i = 0; i < text.size(); ++i)
		if (text[i] >= Char('A') && text[i] <= Char('Z'))
			text[i] = Char(text[i] - Char('A') + Char('a'));

	return text;
}

static bool endsWith(const std::filesystem::path::string_type& text, const std::filesystem::path::string_type& suffix)
{
	return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static bool isFolderInputFile(const std::filesystem::path& path)
{
	std::filesystem::path::string_type name = lowerAscii(path.filename().native());

	// 멈춘 실행이 남긴 임시 파일은 입력으로 보지 않음.
	if (endsWith(name, std::filesystem::path(kFolderTempSuffix).native()))
		return false;

	return endsWith(name, std::filesystem::path(".glb").native());
}

// 목록 모드의 입력을 읽음. numbers 는 files 와 짝이 되는 json 배열 안의 순번(0부터).
// 잘못된 경로가 하나라도 있으면 아무 파일도 건드리지 않게 false 를 돌려줌.
// 없는 파일은 여기서 보지 않음(폴더 모드에서 못 읽는 파일처럼, 처리할 때 그 파일만 실패로 셈).
static bool readFileList(const char* input, std::vector<std::filesystem::path>& files, std::vector<size_t>& numbers)
{
	namespace fs = std::filesystem;

	std::vector<std::string> paths;
	const char* error = NULL;

	std::error_code ec;
	fs::path fullPath = fs::absolute(fs::path(input), ec).lexically_normal();

	if (!parseFileList(ec ? input : longPath(fullPath).string().c_str(), paths, &error))
	{
		fprintf(stderr, "Error loading %s: %s\n", input, error);
		return false;
	}

	std::set<fs::path::string_type> known;

	for (size_t i = 0; i < paths.size(); ++i)
	{
		// json 은 UTF-8 임(프로세스의 코드 페이지와 상관없이).
		fs::path path = fs::path(reinterpret_cast<const char8_t*>(paths[i].c_str())).lexically_normal();

		// 결과를 -o 폴더의 같은 상대 경로에 쓰므로, json 이 있는 폴더 밖을 가리키면 쓸 곳이 -o 밖이 됨.
		if (path.empty() || path.has_root_path() || *path.begin() == fs::path(".."))
		{
			fprintf(stderr, "Error loading %s: \"%s\" is not a relative path inside the folder of this file\n", input, paths[i].c_str());
			return false;
		}

		if (!isFolderInputFile(path))
		{
			fprintf(stderr, "Error loading %s: \"%s\" is not a .glb file\n", input, paths[i].c_str());
			return false;
		}

		// 두 번 적힌 파일은 한 번만 처리함(두 스레드가 같은 파일을 동시에 고치거나 두 번 압축하지 않게).
#ifdef _WIN32
		bool added = known.insert(lowerAscii(path.native())).second;
#else
		bool added = known.insert(path.native()).second;
#endif
		if (added)
		{
			files.push_back(path);
			numbers.push_back(i);
		}
	}

	return true;
}

static int gltfpackFolder(const char* input, bool list, const char* output, const Settings& settings, int jobs)
{
	namespace fs = std::filesystem;

	const char* label = list ? "List" : "Folder";

	try
	{
		std::error_code ec;
		fs::path inRoot = fs::absolute(fs::path(input), ec).lexically_normal();
		fs::path outRoot = ec ? fs::path() : fs::absolute(fs::path(output), ec).lexically_normal();
		if (ec)
		{
			fprintf(stderr, "Error: invalid folder path: %s\n", ec.message().c_str());
			return 2;
		}

		if (fs::exists(outRoot, ec) && !fs::is_directory(outRoot, ec))
		{
			fprintf(stderr, "Error: output %s must be a folder when the input is a folder or a list\n", output);
			return 4;
		}

		std::vector<fs::path> files; // inRoot 기준 상대 경로
		std::vector<size_t> numbers; // 목록 모드: files 와 짝이 되는 목록 안의 순번

		if (list)
		{
			inRoot = inRoot.parent_path();

			if (!readFileList(input, files, numbers))
				return 2;
		}

		fs::create_directories(longPath(outRoot), ec);
		if (ec)
		{
			fprintf(stderr, "Error creating folder %s: %s\n", output, ec.message().c_str());
			return 4;
		}

		// -o 가 -i 아래의 다른 폴더면 그 폴더는 읽지 않음(전에 쓴 결과를 다시 입력으로 읽지 않게).
		fs::path outRelative = outRoot.lexically_relative(inRoot);
		bool skipOutRoot = !outRelative.empty() && outRelative != fs::path(".") && *outRelative.begin() != fs::path("..");

		fs::recursive_directory_iterator it;
		fs::recursive_directory_iterator end;

		if (!list)
			it = fs::recursive_directory_iterator(inRoot, fs::directory_options::skip_permission_denied, ec);

		while (!ec && it != end)
		{
			std::error_code entryError;

			if (it->is_directory(entryError))
			{
				if (skipOutRoot && fs::equivalent(it->path(), outRoot, entryError))
					it.disable_recursion_pending();
			}
			else if (it->is_regular_file(entryError) && isFolderInputFile(it->path()))
			{
				files.push_back(it->path().lexically_relative(inRoot));
			}

			it.increment(ec);
		}

		if (ec)
		{
			fprintf(stderr, "Error reading folder %s: %s\n", input, ec.message().c_str());
			return 2;
		}

		if (files.empty())
		{
			printf("%s: no .glb files in %s\n", label, input);
			return 0;
		}

		// 목록은 적힌 차례대로 처리함(numbers 와 짝이 맞고, 부르는 쪽이 어디까지 처리했는지 알 수 있게).
		if (!list)
			std::sort(files.begin(), files.end());

		// 출력 하위 폴더를 먼저 다 만듦(여러 스레드가 같은 폴더를 동시에 만들지 않게).
		std::vector<fs::path> folders;
		for (size_t i = 0; i < files.size(); ++i)
			if (files[i].has_parent_path())
				folders.push_back(files[i].parent_path());

		std::sort(folders.begin(), folders.end());
		folders.erase(std::unique(folders.begin(), folders.end()), folders.end());

		for (size_t i = 0; i < folders.size(); ++i)
		{
			fs::create_directories(longPath(outRoot / folders[i]), ec);
			if (ec)
			{
				fprintf(stderr, "Error creating folder %s: %s\n", (outRoot / folders[i]).string().c_str(), ec.message().c_str());
				return 4;
			}
		}

		unsigned int threads = jobs > 0 ? unsigned(jobs) : std::thread::hardware_concurrency();
		if (threads < 1)
			threads = 1;
		if (threads > files.size())
			threads = unsigned(files.size());

		printf("%s: %d files, %d threads\n", label, int(files.size()), int(threads));
		fflush(stdout);

		std::atomic<size_t> next(0);
		std::atomic<size_t> done(0);
		std::atomic<size_t> failed(0);
		std::atomic<int> printedPercent(0);
		std::mutex printMutex;

		// 목록 모드는 파일이 끝날 때마다 그 순번을 알려 줌. 부르는 프로그램은 gltfpack 이 중간에 죽어도 이것으로 남은 파일을 이어서 처리할 수 있음.
		// 사람이 보는 콘솔 창에는 찍지 않음(1% 마다 나오는 진행 줄로 충분함).
		bool printItems = list && !isConsole(stdout);

		auto work = [&]()
		{
			for (;;)
			{
				size_t index = next.fetch_add(1);
				if (index >= files.size())
					break;

				bool ok = false;
				std::string source;
				fs::path temp;

				try
				{
					fs::path target = outRoot / files[index];
					source = (inRoot / files[index]).string();
					temp = target;
					temp += kFolderTempSuffix;
					temp = longPath(temp);

					int imageErrors = getImageErrorCount();

					if (gltfpack(longPath(inRoot / files[index]).string().c_str(), temp.string().c_str(), NULL, settings) != 0)
						; // 이유는 gltfpack 이 이미 찍음
					else if (getImageErrorCount() != imageErrors)
					{
						// 텍스처를 잃은 결과임. 제자리 압축이면 원본까지 잃게 되므로 저장하지 않음.
						fprintf(stderr, "Error: textures of %s can not be processed\n", source.c_str());
					}
					else
					{
						// 다 쓴 임시 파일로 바꿔치움(같은 이름이 있으면 덮어씀).
						std::error_code renameError;
						fs::rename(temp, longPath(target), renameError);

						if (renameError)
							fprintf(stderr, "Error saving %s: %s\n", target.string().c_str(), renameError.message().c_str());
						else
							ok = true;
					}
				}
				catch (const std::exception& e)
				{
					fprintf(stderr, "Error processing %s: %s\n", source.c_str(), e.what());
				}
				catch (...)
				{
					fprintf(stderr, "Error processing %s\n", source.c_str());
				}

				if (!ok)
				{
					if (!temp.empty())
					{
						std::error_code removeError;
						fs::remove(temp, removeError);
					}

					failed.fetch_add(1);
					fprintf(stderr, "Failed: %s\n", source.c_str());
				}

				if (printItems)
				{
					std::lock_guard<std::mutex> lock(printMutex);
					printf("List item %d: %s\n", int(numbers[index]), ok ? "ok" : "failed");
					fflush(stdout);
				}

				// 1% 넘어갈 때마다 진행 줄을 찍음.
				size_t count = done.fetch_add(1) + 1;
				int percent = int(count * 100 / files.size());
				int last = printedPercent.load();
				while (percent > last && !printedPercent.compare_exchange_weak(last, percent))
				{
				}

				if (percent > last)
				{
					std::lock_guard<std::mutex> lock(printMutex);
					// failed 를 done 보다 먼저 늘리므로, 끝난 count 개 안의 실패는 모두 들어 있음.
					size_t failures = failed.load();
					printf("%s progress: %d/%d", label, int(count), int(files.size()));
					if (failures)
						printf(", %d failed", int(failures));
					printf("\n");
					fflush(stdout);
				}
			}
		};

		std::vector<std::thread> pool;
		try
		{
			for (unsigned int i = 1; i < threads; ++i)
				pool.emplace_back(work);
		}
		catch (const std::exception&)
		{
			// 스레드를 더 못 만들면 만든 만큼으로 처리함.
		}

		work();

		for (size_t i = 0; i < pool.size(); ++i)
			pool[i].join();

		printf("%s done: %d ok, %d failed\n", label, int(files.size() - failed.load()), int(failed.load()));
		fflush(stdout);

		return failed.load() ? 5 : 0;
	}
	catch (const std::exception& e)
	{
		fprintf(stderr, "Error processing %s: %s\n", input, e.what());
		return 2;
	}
}

// copycd:: renamed from main() so shared library can export gltfMain directly
int gltfMain(int argc, char** argv)
{
	if (!checkModuleName())
	{
		fprintf(stderr, "Error: invalid user.\n");
		exit(1);
	}

#ifndef __wasi__
	setlocale(LC_ALL, "C"); // disable locale specific convention for number parsing/printing
#endif

	meshopt_encodeVertexVersion(0);
	meshopt_encodeIndexVersion(1);

	Settings settings = defaults();
	// copycd:: in order to get base_path.
	std::filesystem::path exeFilePath(argv[0]);
	settings.baseRootPath = exeFilePath.parent_path();

	const char* input = NULL;
	const char* output = NULL;
	const char* report = NULL;
	int folder_jobs = 0; // copycd:: 폴더·목록 모드에서 동시에 처리할 파일 수(0 = CPU 수)
	bool help = false;
	bool test = false;
	bool require_texc = false;

	std::vector<const char*> testinputs;

	for (int i = 1; i < argc; ++i)
	{
		const char* arg = argv[i];

		if (strcmp(arg, "-vp") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.pos_bits = clamp(atoi(argv[++i]), 1, 16);
		}
		else if (strcmp(arg, "-vt") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.tex_bits = clamp(atoi(argv[++i]), 1, 16);
		}
		else if (strcmp(arg, "-vn") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.nrm_bits = clamp(atoi(argv[++i]), 1, 16);
		}
		else if (strcmp(arg, "-vc") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.col_bits = clamp(atoi(argv[++i]), 1, 16);
		}
		else if (strcmp(arg, "-vpi") == 0)
		{
			settings.pos_float = false;
			settings.pos_normalized = false;
		}
		else if (strcmp(arg, "-vpn") == 0)
		{
			settings.pos_float = false;
			settings.pos_normalized = true;
		}
		else if (strcmp(arg, "-vpf") == 0)
		{
			settings.pos_float = true;
		}
		else if (strcmp(arg, "-vtf") == 0)
		{
			settings.tex_float = true;
		}
		else if (strcmp(arg, "-vnf") == 0)
		{
			settings.nrm_float = true;
		}
		else if (strcmp(arg, "-vi") == 0)
		{
			settings.mesh_interleaved = true;
		}
		else if (strcmp(arg, "-gt") == 0)
		{
			settings.mesh_tangents = true;
		}
		else if (strcmp(arg, "-gn") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.mesh_normals = true;
			settings.normals_crease = clamp(float(atof(argv[++i])), 0.f, 180.f);
		}
		else if (strcmp(arg, "-at") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.trn_bits = clamp(atoi(argv[++i]), 1, 24);
		}
		else if (strcmp(arg, "-ar") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.rot_bits = clamp(atoi(argv[++i]), 4, 16);
		}
		else if (strcmp(arg, "-as") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.scl_bits = clamp(atoi(argv[++i]), 1, 24);
		}
		else if (strcmp(arg, "-af") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.anim_freq = clamp(atoi(argv[++i]), 0, 100);
		}
		else if (strcmp(arg, "-ac") == 0)
		{
			settings.anim_const = true;
		}
		else if (strcmp(arg, "-kn") == 0)
		{
			settings.keep_nodes = true;
		}
		else if (strcmp(arg, "-km") == 0)
		{
			settings.keep_materials = true;
		}
		else if (strcmp(arg, "-ke") == 0)
		{
			settings.keep_extras = true;
		}
		else if (strcmp(arg, "-kv") == 0)
		{
			settings.keep_attributes = true;
		}
		// copycd:: 3D Tiles 1.1 의 객체 속성 유지
		else if (strcmp(arg, "-kf") == 0)
		{
			settings.keep_features = true;
		}
		else if (strcmp(arg, "-mdd") == 0)
		{
			fprintf(stderr, "Warning: option -mdd disables mesh deduplication and is temporary; avoid production usage\n");
			settings.mesh_dedup = false;
		}
		else if (strcmp(arg, "-mm") == 0)
		{
			settings.mesh_merge = true;
		}
		else if (strcmp(arg, "-mi") == 0)
		{
			settings.mesh_instancing = true;
		}
		else if (strcmp(arg, "-si") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.simplify_ratio = clamp(float(atof(argv[++i])), 0.f, 1.f);
		}
		else if (strcmp(arg, "-se") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.simplify_error = clamp(float(atof(argv[++i])), 0.f, 1.f);
		}
		else if (strcmp(arg, "-sa") == 0)
		{
			settings.simplify_aggressive = true;
		}
		else if (strcmp(arg, "-slb") == 0)
		{
			settings.simplify_lock_borders = true;
		}
		else if (strcmp(arg, "-sv") == 0)
		{
			settings.simplify_update = true;
		}
		else if (strcmp(arg, "-sp") == 0)
		{
			settings.simplify_permissive = true;
		}
		else if (strcmp(arg, "-tu") == 0)
		{
			settings.texture_ktx2 = true;

			unsigned int mask = ~0u;
			if (i + 1 < argc && isalpha(argv[i + 1][0]))
				mask = textureMask(argv[++i]);

			applySetting(settings.texture_mode, TextureMode_UASTC, mask);
		}
		else if (strcmp(arg, "-tc") == 0)
		{
			settings.texture_ktx2 = true;

			unsigned int mask = ~0u;
			if (i + 1 < argc && isalpha(argv[i + 1][0]))
				mask = textureMask(argv[++i]);

			applySetting(settings.texture_mode, TextureMode_ETC1S, mask);
		}
		else if (strcmp(arg, "-tw") == 0)
		{
			settings.texture_webp = true;

			unsigned int mask = ~0u;
			if (i + 1 < argc && isalpha(argv[i + 1][0]))
				mask = textureMask(argv[++i]);

			applySetting(settings.texture_mode, TextureMode_WebP, mask);
		}
		else if (strcmp(arg, "-tq") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			require_texc = true;

			int quality = clamp(atoi(argv[++i]), 1, 10);
			applySetting(settings.texture_quality, quality);
		}
		else if (strcmp(arg, "-tq") == 0 && i + 2 < argc && isalpha(argv[i + 1][0]) && isdigit(argv[i + 2][0]))
		{
			require_texc = true;

			unsigned int mask = textureMask(argv[++i]);
			int quality = clamp(atoi(argv[++i]), 1, 10);
			applySetting(settings.texture_quality, quality, mask);
		}
		else if (strcmp(arg, "-ts") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			require_texc = true;

			float scale = clamp(float(atof(argv[++i])), 0.f, 1.f);
			applySetting(settings.texture_scale, scale);
		}
		else if (strcmp(arg, "-ts") == 0 && i + 2 < argc && isalpha(argv[i + 1][0]) && isdigit(argv[i + 2][0]))
		{
			require_texc = true;

			unsigned int mask = textureMask(argv[++i]);
			float scale = clamp(float(atof(argv[++i])), 0.f, 1.f);
			applySetting(settings.texture_scale, scale, mask);
		}
		else if (strcmp(arg, "-tl") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			require_texc = true;

			int limit = atoi(argv[++i]);
			applySetting(settings.texture_limit, limit);
		}
		else if (strcmp(arg, "-tl") == 0 && i + 2 < argc && isalpha(argv[i + 1][0]) && isdigit(argv[i + 2][0]))
		{
			require_texc = true;

			unsigned int mask = textureMask(argv[++i]);
			int limit = atoi(argv[++i]);
			applySetting(settings.texture_limit, limit, mask);
		}
		else if (strcmp(arg, "-tp") == 0)
		{
			require_texc = true;

			settings.texture_pow2 = true;
		}
		else if (strcmp(arg, "-tfy") == 0)
		{
			require_texc = true;

			settings.texture_flipy = true;
		}
		else if (strcmp(arg, "-tr") == 0)
		{
			settings.texture_ref = true;
		}
		else if (strcmp(arg, "-tj") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.texture_jobs = clamp(atoi(argv[++i]), 0, 128);
		}
		else if (strcmp(arg, "-gsd") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			settings.splats_dim = clamp(atoi(argv[++i]), 0, 3);
		}
		else if (strcmp(arg, "-noq") == 0)
		{
			// TODO: Warn if -noq is used and suggest -vpf instead; use -noqq to silence
			settings.quantize = false;
		}
		// copycd:: 폴더 모드에서 동시에 처리할 파일 수
		else if (strcmp(arg, "-j") == 0 && i + 1 < argc && isdigit(argv[i + 1][0]))
		{
			folder_jobs = clamp(atoi(argv[++i]), 0, 1024);
		}
		else if (strcmp(arg, "-i") == 0 && i + 1 < argc && !input)
		{
			input = argv[++i];
		}
		else if (strcmp(arg, "-o") == 0 && i + 1 < argc && !output)
		{
			output = argv[++i];
		}
		else if (strcmp(arg, "-r") == 0 && i + 1 < argc && !report)
		{
			report = argv[++i];
		}
		else if (strcmp(arg, "-c") == 0)
		{
			settings.compress = true;
		}
		else if (strcmp(arg, "-cc") == 0)
		{
			settings.compress = true;
			settings.compressmore = true;
		}
		else if (strcmp(arg, "-cf") == 0)
		{
			settings.compress = true;
			settings.fallback = true;
		}
		else if (strcmp(arg, "-cz") == 0)
		{
			settings.compress = true;
			settings.compressmore = true;
			settings.compresskhr = true;
		}
		else if (strcmp(arg, "-ce") == 0 && i + 1 < argc && (strcmp(argv[i + 1], "khr") == 0 || strcmp(argv[i + 1], "ext") == 0))
		{
			settings.compress = true;
			settings.compresskhr = strcmp(argv[++i], "khr") == 0;
		}
		else if (strcmp(arg, "-v") == 0)
		{
			settings.verbose = 1;
		}
		else if (strcmp(arg, "-vv") == 0)
		{
			settings.verbose = 2;
		}
		else if (strcmp(arg, "-h") == 0)
		{
			help = true;
		}
		else if (strcmp(arg, "-test") == 0)
		{
			test = true;
		}
		else if (arg[0] == '-')
		{
			fprintf(stderr, "Unrecognized option %s\n", arg);
			return 1;
		}
		else if (test)
		{
			testinputs.push_back(arg);
		}
		else
		{
			fprintf(stderr, "Expected option, got %s instead\n", arg);
			return 1;
		}
	}

	// copycd:: 한때, thread를 적용하면, 오류가 있어서 count=1로 했으나 이제는 버그가 없음.
	// 그러나, 외부에서 thread로 gltfpack을 실행할때, 여기서도 thread를 사용하면 부하가 걸림.
	// 그래서, 기본으로 1로 수행함. thread를 수행하려면, 옵션으로 갯수를 지정하면됨.
	settings.texture_jobs = 1;

	// copycd::
	if (settings.verbose > 0)
	{
		printf("heliosen.gltfpack %s\n", programVersion);
	}

	// shortcut for gltfpack -v
	if (settings.verbose && argc == 2)
	{
		// copycd::
		printf("heliosen.gltfpack %s\n", getVersion().c_str());
		return 0;
	}

	if (test)
	{
		for (size_t i = 0; i < testinputs.size(); ++i)
		{
			const char* path = testinputs[i];

			printf("%s\n", path);
			gltfpack(path, NULL, NULL, settings);
		}

		return 0;
	}

	if (!input || !output || help)
	{
		// copycd::
		fprintf(stderr, "heliosen.gltfpack %s\n", getVersion().c_str());
		fprintf(stderr, "Usage: gltfpack [options] -i input -o output\n");

		if (help)
		{
			fprintf(stderr, "\nBasics:\n");
			fprintf(stderr, "\t-i file: input file to process, .gltf/.glb/.obj/.ply\n");
			// copycd::
			fprintf(stderr, "\t-i folder: process every .glb in the folder and its subfolders; -o is then a folder (it can be the same folder)\n");
			fprintf(stderr, "\t-i list.json: process only the .glb files in the list, a JSON array of paths relative to the folder of list.json; -o is then a folder (it can be the same folder)\n");
			fprintf(stderr, "\t-o file: output file path, .gltf/.glb\n");
			fprintf(stderr, "\t-c: produce compressed gltf/glb files (-cc/-cz for higher compression ratio)\n");
			// copycd::
			fprintf(stderr, "\t-j N: process N files at once when the input is a folder or a list (default: number of CPUs)\n");
			fprintf(stderr, "\nTextures:\n");
			fprintf(stderr, "\t-tc: convert all textures to KTX2 with BasisU supercompression\n");
			fprintf(stderr, "\t-tu: use UASTC when encoding textures (much higher quality and much larger size)\n");
			fprintf(stderr, "\t-tw: convert all textures to WebP\n");
			fprintf(stderr, "\t-tq N: set texture encoding quality (default: 8; N should be between 1 and 10)\n");
			fprintf(stderr, "\t-ts R: scale texture dimensions by the ratio R (default: 1; R should be between 0 and 1)\n");
			fprintf(stderr, "\t-tl N: limit texture dimensions to N pixels (default: 0 = no limit)\n");
			fprintf(stderr, "\t-tp: resize textures to nearest power of 2 to conform to WebGL1 restrictions\n");
			fprintf(stderr, "\t-tfy: flip textures along Y axis during BasisU supercompression\n");
			fprintf(stderr, "\t-tj N: use N threads when compressing textures\n");
			fprintf(stderr, "\t-tr: keep referring to original texture paths instead of copying/embedding images\n");
			fprintf(stderr, "\tTexture classes:\n");
			fprintf(stderr, "\t-tc C: use ETC1S when encoding textures of class C\n");
			fprintf(stderr, "\t-tu C: use UASTC when encoding textures of class C\n");
			fprintf(stderr, "\t-tw C: use WebP when encoding textures of class C\n");
			fprintf(stderr, "\t-tq C N: set texture encoding quality for class C\n");
			fprintf(stderr, "\t-ts C R: scale texture dimensions for class C\n");
			fprintf(stderr, "\t-tl C N: limit texture dimensions for class C\n");
			fprintf(stderr, "\t... where C is a comma-separated list (no spaces) with valid values color,normal,attrib\n");
			fprintf(stderr, "\nSimplification:\n");
			fprintf(stderr, "\t-si R: simplify meshes targeting triangle/point count ratio R (default: 1; R should be between 0 and 1)\n");
			fprintf(stderr, "\t-se E: limit simplification error to E (default: 0.01 = 1%% deviation; E should be between 0 and 1)\n");
			fprintf(stderr, "\t-sv: simplify with vertex position and attribute optimization\n");
			fprintf(stderr, "\t-sp: use permissive simplification mode to allow simplification across attribute discontinuities\n");
			fprintf(stderr, "\t-sa: aggressively simplify to the target ratio disregarding quality\n");
			fprintf(stderr, "\t-slb: lock border vertices during simplification to avoid gaps on connected meshes\n");
			fprintf(stderr, "\nVertex precision:\n");
			fprintf(stderr, "\t-vp N: use N-bit quantization for positions (default: 14; N should be between 1 and 16)\n");
			fprintf(stderr, "\t-vt N: use N-bit quantization for texture coordinates (default: 12; N should be between 1 and 16)\n");
			fprintf(stderr, "\t-vn N: use N-bit quantization for normals (default: 8; N should be between 1 and 16) and tangents (up to 8-bit)\n");
			fprintf(stderr, "\t-vc N: use N-bit quantization for colors (default: 8; N should be between 1 and 16)\n");
			fprintf(stderr, "\nVertex positions:\n");
			fprintf(stderr, "\t-vpi: use integer attributes for positions (default)\n");
			fprintf(stderr, "\t-vpn: use normalized attributes for positions\n");
			fprintf(stderr, "\t-vpf: use floating point attributes for positions\n");
			fprintf(stderr, "\nVertex attributes:\n");
			fprintf(stderr, "\t-vtf: use floating point attributes for texture coordinates\n");
			fprintf(stderr, "\t-vnf: use floating point attributes for normals\n");
			fprintf(stderr, "\t-vi: use interleaved vertex attributes (reduces compression efficiency)\n");
			fprintf(stderr, "\t-gt: generate tangent frames when needed, replacing existing tangents\n");
			fprintf(stderr, "\t-gn A: generate normals when absent, using crease angle A (degrees)\n");
			fprintf(stderr, "\t-kv: keep source vertex attributes even if they aren't used\n");
			fprintf(stderr, "\nAnimations:\n");
			fprintf(stderr, "\t-at N: use N-bit quantization for translations (default: 16; N should be between 1 and 24)\n");
			fprintf(stderr, "\t-ar N: use N-bit quantization for rotations (default: 12; N should be between 4 and 16)\n");
			fprintf(stderr, "\t-as N: use N-bit quantization for scale (default: 16; N should be between 1 and 24)\n");
			fprintf(stderr, "\t-af N: resample animations at N Hz (default: 30; use 0 to disable)\n");
			fprintf(stderr, "\t-ac: keep constant animation tracks even if they don't modify the node transform\n");
			fprintf(stderr, "\nGaussian Splats:\n");
			fprintf(stderr, "\t-gsd N: keep spherical harmonics up to degree N (default: 2; N should be between 0 and 3)\n");
			fprintf(stderr, "\nScene:\n");
			fprintf(stderr, "\t-kn: keep named nodes and meshes attached to named nodes so that named nodes can be transformed externally\n");
			fprintf(stderr, "\t-km: keep named materials and disable named material merging\n");
			fprintf(stderr, "\t-ke: keep extras data\n");
			fprintf(stderr, "\t-kf: keep 3D Tiles feature properties (EXT_mesh_features and property tables in EXT_structural_metadata); without it, only ccdCurve and EXT_parametric_surfaces are kept\n");
			fprintf(stderr, "\t-mm: merge instances of the same mesh together when possible\n");
			fprintf(stderr, "\t-mi: use EXT_mesh_gpu_instancing when serializing multiple mesh instances\n");
			fprintf(stderr, "\nMiscellaneous:\n");
			fprintf(stderr, "\t-cf: produce compressed gltf/glb files with fallback for loaders that don't support compression\n");
			fprintf(stderr, "\t-ce ext|khr: use EXT or KHR version of meshopt compression extension for compression\n");
			fprintf(stderr, "\t-noq: disable quantization; produces much larger glTF files with no extensions\n");
			fprintf(stderr, "\t-v: verbose output (when used with other options)\n");
			fprintf(stderr, "\t-v: print version (when used without other options)\n");
			fprintf(stderr, "\t-r file: output a JSON report to file\n");
			fprintf(stderr, "\t-h: display this help and exit\n");
		}
		else
		{
			fprintf(stderr, "\nBasics:\n");
			fprintf(stderr, "\t-i file: input file to process, .gltf/.glb/.obj/.ply\n");
			// copycd::
			fprintf(stderr, "\t-i folder: process every .glb in the folder and its subfolders; -o is then a folder (it can be the same folder)\n");
			fprintf(stderr, "\t-i list.json: process only the .glb files in the list, a JSON array of paths relative to the folder of list.json; -o is then a folder (it can be the same folder)\n");
			fprintf(stderr, "\t-o file: output file path, .gltf/.glb\n");
			fprintf(stderr, "\t-c: produce compressed gltf/glb files (-cc/-cz for higher compression ratio)\n");
			fprintf(stderr, "\t-tc: convert all textures to KTX2 with BasisU supercompression\n");
			fprintf(stderr, "\t-tw: convert all textures to WebP\n");
			fprintf(stderr, "\t-si R: simplify meshes targeting triangle/point count ratio R (between 0 and 1)\n");
			// copycd::
			fprintf(stderr, "\nRun heliosen.gltfpack -h to display a full list of options\n");
		}

		return 1;
	}

	if (require_texc && !settings.texture_ktx2 && !settings.texture_webp)
	{
		fprintf(stderr, "Texture processing is only supported when texture compression is enabled via -tc/-tu/-tw\n");
		return 1;
	}

	if (settings.texture_ref && (settings.texture_ktx2 || settings.texture_webp))
	{
		fprintf(stderr, "Option -tr currently can not be used together with texture compression\n");
		return 1;
	}

	if (settings.fallback && settings.compressmore)
	{
		fprintf(stderr, "Option -cf can not be used together with -cc\n");
		return 1;
	}

	if (settings.fallback && (settings.pos_float || settings.tex_float || settings.nrm_float))
	{
		fprintf(stderr, "Option -cf can not be used together with -vpf, -vtf or -vnf\n");
		return 1;
	}

#ifdef GLTFPACK_NO_EXPERIMENTAL
	if (settings.mesh_normals)
	{
		fprintf(stderr, "Option -gn is not available in this build\n");
		return 1;
	}
#endif

	if (settings.keep_nodes && (settings.mesh_merge || settings.mesh_instancing))
		fprintf(stderr, "Warning: option -kn disables mesh merge (-mm) and mesh instancing (-mi) optimizations\n");

	// copycd:: 폴더 모드와 목록 모드(gltfpackFolder). -i 가 폴더면 그 아래 .glb 를 모두, .json 파일이면 거기 적힌 .glb 만 처리함.
	std::error_code folderError;
	bool folder = std::filesystem::is_directory(std::filesystem::path(input), folderError);
	if (folder || getExtension(input) == ".json")
	{
		if (report)
		{
			fprintf(stderr, "Option -r can not be used with a folder or a list input\n");
			return 1;
		}

		return gltfpackFolder(input, /* list= */ !folder, output, settings, folder_jobs);
	}

	return gltfpack(input, output, report, settings);
}
#endif

#ifdef __wasi__
extern "C" int pack(int argc, char** argv)
{
	chdir("/gltfpack-$pwd");

	int result = main(argc, argv);
	fflush(NULL);
	return result;
}
#endif

#ifdef GLTFFUZZ
extern "C" size_t LLVMFuzzerMutate(uint8_t* data, size_t size, size_t max_size);

extern "C" size_t LLVMFuzzerCustomMutator(uint8_t* data, size_t size, size_t max_size, unsigned int seed)
{
	// parse glTF/JSON chunk headers
	if (size < 28 || memcmp(data, "glTF", 4) != 0 || memcmp(data + 16, "JSON", 4) != 0)
		return LLVMFuzzerMutate(data, size, max_size);

	uint32_t total_size, json_size;
	memcpy(&total_size, data + 8, 4);
	memcpy(&json_size, data + 12, 4);

	// parse BIN chunk header (note, we assume it's required for simplicity)
	if (json_size > size - 28 || memcmp(data + 24 + json_size, "BIN", 4) != 0)
		return LLVMFuzzerMutate(data, size, max_size);

	uint32_t bin_size;
	memcpy(&bin_size, data + 20 + json_size, 4);

	// final validation; note that all chunks must be 4 byte aligned
	if (total_size != size || bin_size > size - 28 - json_size || 28 + json_size + bin_size != size || ((bin_size | json_size) & 3) != 0)
		return LLVMFuzzerMutate(data, size, max_size);

	// pick chunk to mutate; we default to mutating JSON but mutate BIN with 10% probability
	bool mutate_bin = seed % 10 == 0;
	size_t target_offset = mutate_bin ? 28 + json_size : 20;
	size_t target_size = mutate_bin ? bin_size : json_size;

	size_t target_capacity = (max_size - (size - target_size)) & ~3;

	// mutate chunk and pad it to 4 byte boundary to maintain GLB alignment
	std::vector<uint8_t> target(data + target_offset, data + target_offset + target_size);
	target.resize(target_capacity);
	target.resize(LLVMFuzzerMutate(target.data(), target_size, target_capacity));
	target.resize((target.size() + 3) & ~3, mutate_bin ? 0 : ' ');

	uint32_t new_target_size = uint32_t(target.size());
	uint32_t new_total_size = uint32_t(size - target_size + new_target_size);

	// patch the target chunk and update chunk length as well as total length
	memmove(data + target_offset + new_target_size, data + target_offset + target_size, size - target_offset - target_size);
	memcpy(data + target_offset, target.data(), new_target_size);
	memcpy(data + 8, &new_total_size, 4);
	memcpy(data + target_offset - 8, &new_target_size, 4);

	return new_total_size;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* buffer, size_t size)
{
	Settings settings = defaults();

	settings.texture_embed = true;

	std::vector<Mesh> meshes;
	std::vector<Animation> animations;

	const char* error = NULL;
	cgltf_data* data = parseGlb(buffer, size, meshes, animations, &error);

	// this is a difficult tradeoff
	// returning 0 on files that fail to parse means that fuzzing is more incremental: files with errors are put into the corpus,
	// and the subsequent mutations may lead to discovering more interesting inputs, including valid ones that are difficult to find otherwise.
	// however, this leads to most of the corpus being invalid, and we very rarely get useful coverage for actual gltfpack processing.
	// for now we just focus on valid files, as we expect cgltf parser itself to be bulletproof as it's fuzzed separately.
	if (error)
		return -1;

	std::string json, bin, fallback;
	size_t fallback_size = 0;
	process(data, NULL, NULL, NULL, meshes, animations, settings, json, bin, fallback, fallback_size, "KHR_meshopt_compression", Metadata(), Surfaces());

	cgltf_free(data);

	return 0;
}
#endif
