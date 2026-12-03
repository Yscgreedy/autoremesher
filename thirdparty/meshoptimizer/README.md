# meshoptimizer (vendored subset)

Upstream: https://github.com/zeux/meshoptimizer
Version: 1.2 (`MESHOPTIMIZER_VERSION 1020`)
License: MIT (see LICENSE.md)

Vendored files, all taken from the v1.2 tag:

- `src/meshoptimizer.h`     - public API
- `src/simplifier.cpp`      - `meshopt_simplify`, `meshopt_simplifyScale`
- `src/indexgenerator.cpp`  - `meshopt_generateVertexRemap`, `meshopt_remapVertexBuffer`,
                              `meshopt_remapIndexBuffer`
- `src/vcacheoptimizer.cpp` - `meshopt_optimizeVertexCache` (vertex cache order)
- `src/vfetchoptimizer.cpp` - `meshopt_optimizeVertexFetch`,
                              `meshopt_optimizeVertexFetchRemap` (vertex fetch order)
- `src/vertexcodec.cpp`     - `meshopt_encodeVertexBufferLevel`,
                              `meshopt_decodeVertexBuffer` (`EXT_meshopt_compression`)
- `src/indexcodec.cpp`      - `meshopt_encodeIndexBuffer`, `meshopt_encodeIndexSequence`,
                              `meshopt_decodeIndexBuffer`, `meshopt_decodeIndexSequence`
- `src/vertexfilter.cpp`    - `meshopt_decodeFilterOct`, `meshopt_decodeFilterQuat`,
                              `meshopt_decodeFilterExp` (`EXT_meshopt_compression` filters)

These translation units link on their own; the rest of the library (meshlets,
clusterisation, spatial order) is not used here.

Two consumers, two jobs:

- `AutoRemesher::resample` uses the simplifier as a decimation pre-pass for inputs
  that are too dense for the isotropic remesher to coarsen directly.
- `src/cli/cli_gltf_export.cpp` runs the two optimizer passes over every exported
  primitive (M13): the vertex cache pass reorders each primitive's index buffer and
  the vertex fetch pass puts the vertex streams in the order that buffer asks for.
  Both only permute, so the exported geometry is unchanged - the AR_quads corner
  list and the per-material triangle buckets are remapped with the vertices.
