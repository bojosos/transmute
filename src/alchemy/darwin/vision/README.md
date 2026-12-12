# Vision

`/System/Library/Frameworks/Vision.framework/Versions/A/Vision` (alchemy-fx).

* **Image requests** accept upright CGImages, ImageIO data or file URLs and
  BGRA, RGBA, ARGB or 8-bit grayscale CVPixelBuffers. The handler shares
  decoded pixels across requests, sets each request's results and invokes
  its completion block. Images are limited to 16,777,216 pixels.
* **Text recognition** uses [Windows.Media.Ocr](https://learn.microsoft.com/en-us/uwp/api/windows.media.ocr.ocrengine)
  on Windows builds with C++/WinRT and an installed recognizer. Discovery
  reports the host's available languages. The first supported preference
  selects the recognizer. Each line yields one candidate and a normalized
  lower-left bounding box. Minimum text height filters lines. Windows
  supplies no confidence score, so confidence remains zero. Recognition
  level and correction preferences are retained as hints. Custom words,
  unavailable languages and missing OCR backends fail explicitly.
* **Foreground segmentation** uses the median border color, Otsu thresholding
  and four-connected components. It works best with distinct subjects on a
  uniform background. The mask contains up to 255 instance labels with zero
  for background. Selected instances produce binary Float32 masks at source
  resolution. This algorithm has no semantic or person recognition.
* **Unsupported requests** such as barcodes and face landmarks return NO
  with a `com.apple.Vision` NSError (code 8). CIImage and rotated inputs
  are unsupported. No barcode symbologies are advertised.
* **Registration:** `install_vision`, one row of the installer table after the
  fill-only set (fill-only, through `gui::values::Provider`). Chrome 155 first
  linked the framework.
* **Tests** run as `alchemy_gui_vision` and `alchemy_gui_vision_analysis`.
