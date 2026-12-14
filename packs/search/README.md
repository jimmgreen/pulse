# Search pack resources

The build fetches pinned PP-OCRv6 small detection and recognition weights from PaddlePaddle, BGE small zh v1.5 quantized weights from Xenova, and ONNX Runtime CPU for Windows x64. See [the preparation script](../../scripts/prepare_search_pack.py) for immutable revisions, checksums and asset names. An offline build can supply the same files via PULSE_SEARCH_ASSET_CACHE.

The UTF-8 dictionary contains the 18,708 entries of PostProcess.character_dict from the matching recognition model's inference.yml in order, one entry per LF. The decoder adds the CTC blank and the trailing space. Treat the file as binary to preserve entries on Windows.

Distribute the two model licenses and ONNX Runtime license and notices with the models. No model is downloaded by a running inference session.

## Use and verification

The existing content pack key covers one download and one integrity check for all search files. File names and ordinary text searches never need a semantic model. The document helper recognizes text in PNG, JPEG, BMP and TIFF images and on PDF pages without visible text. PDF pages with text use PDFium extraction. Image inputs are limited to 32 MiB, 64 million pixels per frame and 128 frames.

In the content search field, try 语义:出差怎么报销, 語意:出差怎麼報銷 or semantic:出差怎么报销. The local model is for Chinese. This mode returns a snapshot. An exact phrase hit takes precedence. Questions containing digits, very short queries and queries longer than 510 UTF-16 units use exact matching only. Filters and exclusions still apply.

Semantic fallback samples up to 16,384 UTF-16 units per file, 2,097,152 in total and 4,096 passages per query. The client receives a truncation flag when the budget is exceeded. At most five related files are returned. A search session can reuse 4,096 embeddings keyed by the SHA-256 of the passage. Closing or switching the session releases the model and vectors after in-flight work finishes.

Build the pulse_search_pack_test target and run the following in a Windows x64 developer shell, with a new test directory each time.

    python scripts/test_search_pack.py --build build --run bench_data/search-pack/smoke-01

The test uses the compiled catalog, compressed local assets and production installer in an isolated profile. It also needs the matching pdfium.dll from the build. It never installs a pack in the user's profile.
