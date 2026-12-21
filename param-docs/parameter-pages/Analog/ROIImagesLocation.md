# Parameter `ROIImagesLocation`
Default Value: `/log/analog`

Location to store separated analog images on the SD-Card.

!!! Warning
    A SD-Card has limited write cycles. Since the device does not do [Wear Leveling](https://en.wikipedia.org/wiki/Wear_leveling), this can wear out your SD-Card!

!!! Note "This fork"
    Setting the parameter switches image saving on. Images are not written to this folder:
    they go to a ring of preallocated slots on the card's image partition (written in place,
    no new files), and the last part of the location (e.g. `digit`) becomes the first part of
    each image's name in the index. List them with `GET /api/v1/images?kind=roi|raw&day=YYYY-MM-DD`
    and fetch one with `GET /api/v1/image?kind=..&slot=N`, or use the "Saved Images" page.
