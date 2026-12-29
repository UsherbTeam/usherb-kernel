   /* SPDX-License-Identifier: GPL-2.0-only */
   /* Imported into drisw_present_texture in this private Mesa build.
    * Only an unscaled, single-sample X11 image can be presented. Resolve
    * the actual SVGA render target through Gallium's transfer interface
    * after the normal DRI flush and fence. The client never maps scanout. */
   const __DRIswrastLoaderExtension *loader = screen->swrast_loader;
   if (!pipe || !ptex || !loader || loader->base.version < 3 || !loader->putImage2 ||
       ptex->nr_samples > 1 || ptex->width0 < 64 || ptex->width0 > 800 ||
       ptex->height0 < 64 || ptex->height0 > 600 ||
       (ptex->format != PIPE_FORMAT_B8G8R8A8_UNORM &&
        ptex->format != PIPE_FORMAT_B8G8R8X8_UNORM &&
        ptex->format != PIPE_FORMAT_B8G8R8A8_SRGB &&
        ptex->format != PIPE_FORMAT_B8G8R8X8_SRGB))
      return;

   int x = 0, y = 0, width = ptex->width0, height = ptex->height0;
   if (nrects) {
      if (nrects != 1 || !sub_box || sub_box->x < 0 || sub_box->y < 0 ||
          sub_box->width < 1 || sub_box->height < 1 ||
          sub_box->width > width || sub_box->height > height ||
          sub_box->x > width - sub_box->width || sub_box->y > height - sub_box->height)
         return;
      x = sub_box->x;
      y = sub_box->y;
      width = sub_box->width;
      height = sub_box->height;
   }
   struct pipe_transfer *transfer = NULL;
   unsigned char *data = pipe_texture_map(pipe, ptex, 0, 0, PIPE_MAP_READ,
                                         x, y, width, height, &transfer);
   if (!data || !transfer)
      return;
   if (transfer->stride >= (unsigned)width * 4 && transfer->stride <= 32768)
      put_image2(drawable, data, x, y, width, height, transfer->stride);
   pipe_texture_unmap(pipe, transfer);
