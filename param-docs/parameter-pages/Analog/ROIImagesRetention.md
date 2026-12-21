# Parameter `ROIImagesRetention`
Default Value: `3`

Unit: Days

Days to keep the separated analog images (`0` = forever).

!!! Note "This fork"
    Ignored (logged once at boot). Saved images go to a ring of preallocated slots on the
    card's image partition (partition 3); when the ring is full the oldest image is
    overwritten, so how long images are kept depends on the slot count chosen when the card
    was prepared (`tools/sdcard/prepare_sdcard.py`). Saving is switched on and off with the
    `*ImagesLocation` parameter.
