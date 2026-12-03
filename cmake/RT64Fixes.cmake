# Compile corrected copies of the affected RT64 units without changing the external checkout.
function(recomp_rt64_replace relative_path old new)
    set(input "${_rt64_src}/${relative_path}")
    file(READ "${input}" source)
    get_filename_component(name "${relative_path}" NAME)
    get_filename_component(includes "${input}" DIRECTORY)
    set(output "${CMAKE_CURRENT_BINARY_DIR}/rt64-fixes/${name}")
    string(FIND "${source}" "${old}" location)
    if(location EQUAL -1)
        message(FATAL_ERROR "RT64 ${relative_path} changed; review the v64recomp correction")
    endif()
    string(REPLACE "${old}" "${new}" source "${source}")
    file(CONFIGURE OUTPUT "${output}" CONTENT "${source}" @ONLY)
    get_target_property(sources rt64 SOURCES)
    list(FIND sources "${input}" index)
    if(index EQUAL -1)
        message(FATAL_ERROR "RT64 source not found in target: ${input}")
    endif()
    list(REMOVE_AT sources ${index})
    list(APPEND sources "${output}")
    set_property(TARGET rt64 PROPERTY SOURCES "${sources}")
    set_property(SOURCE "${output}" TARGET_DIRECTORY rt64 APPEND PROPERTY INCLUDE_DIRECTORIES "${includes}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")
endfunction()

set(rt64_depth_old "        p[2][2] = vp[0][2] / v[0][2];")
set(rt64_depth_new [=[        // Pivot on the largest view-axis component. A fixed X pivot can be
        // zero at the starting camera, or amplify 16.16 quantization on turns.
        unsigned depthAxis = 0;
        for (unsigned axis = 1; axis < 3; axis++) {
            if (std::abs(float(v[axis][2])) > std::abs(float(v[depthAxis][2])))
                depthAxis = axis;
        }
        if (float(v[depthAxis][2]) == 0.0f) {
            v = hlslpp::float4x4::identity();
            p = vp;
            return;
        }
        p[2][2] = vp[depthAxis][2] / v[depthAxis][2];]=])
recomp_rt64_replace("common/rt64_math.cpp" "${rt64_depth_old}" "${rt64_depth_new}")

set(rt64_primitive_depth_old "        const float Fixed15ToFloat = 1.0f / 32767.0f;")
set(rt64_primitive_depth_new [=[        // Primitive Z is 0.15 fixed point, not an inclusive [0, 1] UNORM.
        // Mapping 0x7fff to 1.0 rejects far-depth draws against a cleared
        // depth buffer under LESS (Hexen uses this to mask its sky).
        const float Fixed15ToFloat = 1.0f / 32768.0f;]=])
recomp_rt64_replace("hle/rt64_rdp.cpp" "${rt64_primitive_depth_old}" "${rt64_primitive_depth_new}")

set(rt64_lookat_old [=[                    // FIXME: We assume the same look at is used throughout the entire draw call, so we only check the first vertex.
                    const uint32_t curVertexIndex = curWorkload.drawData.faceIndices[curCall.meshDesc.faceIndicesStart];
                    const uint32_t prevVertexIndex = prevWorkload.drawData.faceIndices[prevCall.meshDesc.faceIndicesStart];
                    const uint32_t curLookAtIndex = curWorkload.drawData.lookAtIndices[curVertexIndex] >> RSP_LOOKAT_INDEX_SHIFT;
                    const uint32_t prevLookAtIndex = prevWorkload.drawData.lookAtIndices[prevVertexIndex] >> RSP_LOOKAT_INDEX_SHIFT;
                    lookAtCheckSet.emplace(curLookAtIndex, prevLookAtIndex);]=])
set(rt64_lookat_new [=[                    // Matching below uses the first workload's arrays. Indices from
                    // another workload are not interchangeable, even if in range.
                    if ((curProjIndices.workloadIndex != firstCurProjIndices.workloadIndex) ||
                        (prevProjIndices.workloadIndex != firstPrevProjIndices.workloadIndex)) {
                        continue;
                    }

                    // FIXME: We assume the same look at is used throughout the entire draw call, so we only check the first vertex.
                    if ((curCall.meshDesc.faceIndicesStart >= curWorkload.drawData.faceIndices.size()) ||
                        (prevCall.meshDesc.faceIndicesStart >= prevWorkload.drawData.faceIndices.size())) {
                        continue;
                    }
                    const uint32_t curVertexIndex = curWorkload.drawData.faceIndices[curCall.meshDesc.faceIndicesStart];
                    const uint32_t prevVertexIndex = prevWorkload.drawData.faceIndices[prevCall.meshDesc.faceIndicesStart];
                    if ((curVertexIndex >= curWorkload.drawData.lookAtIndices.size()) ||
                        (prevVertexIndex >= prevWorkload.drawData.lookAtIndices.size())) {
                        continue;
                    }
                    const uint32_t curLookAt = curWorkload.drawData.lookAtIndices[curVertexIndex];
                    const uint32_t prevLookAt = prevWorkload.drawData.lookAtIndices[prevVertexIndex];
                    // Geometry mode at draw time can differ from vertex load time.
                    // Explicit ST modification also disables texture gen per vertex.
                    if (!(curLookAt & RSP_LOOKAT_INDEX_ENABLED) || !(prevLookAt & RSP_LOOKAT_INDEX_ENABLED)) {
                        continue;
                    }
                    const uint32_t curLookAtIndex = curLookAt >> RSP_LOOKAT_INDEX_SHIFT;
                    const uint32_t prevLookAtIndex = prevLookAt >> RSP_LOOKAT_INDEX_SHIFT;
                    if ((curLookAtIndex >= firstCurWorkloadMap.lookAt.size()) ||
                        (prevLookAtIndex >= firstCurWorkloadMap.prevLookAtMapped.size()) ||
                        (curLookAtIndex >= curWorkload.drawData.rspLookAt.size()) ||
                        (prevLookAtIndex >= prevWorkload.drawData.rspLookAt.size()) ||
                        ((firstPrevWorkloadMap != nullptr) && (prevLookAtIndex >= firstPrevWorkloadMap->lookAt.size()))) {
                        continue;
                    }
                    lookAtCheckSet.emplace(curLookAtIndex, prevLookAtIndex);]=])
recomp_rt64_replace("hle/rt64_game_frame.cpp" "${rt64_lookat_old}" "${rt64_lookat_new}")

# GBI signatures can be recognized even when the fork has no decoder for them.
# Avoid dispatching through the Unknown entry in either build configuration.
set(rt64_gbi_entry "        GBI &gbi = gbiCache[uint32_t(matchingInstance->ucode)];")
recomp_rt64_replace("gbi/rt64_gbi.cpp" "${rt64_gbi_entry}" "        if (matchingInstance->ucode == GBIUCode::Unknown) {
            return nullptr;
        }

${rt64_gbi_entry}")
