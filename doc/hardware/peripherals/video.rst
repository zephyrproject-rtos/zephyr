.. _video_api:

Video
#####

The video driver API offers a generic interface to video devices.

Basic Operation
***************

Video Device
============

A video device is the abstraction of a hardware or software video function,
which can produce, process, consume or transform video data. The video API is
designed to offer flexible way to create, handle and combine various video
devices.

Endpoint
========

Each video device can have one or more endpoints. Output endpoints configure
video output function and generate data. Input endpoints configure video input
function and consume data.

Video Buffer
============

A video buffer provides the transport mechanism for the data. There is no
particular requirement on the content. The requirement for the content is
defined by the endpoint format. A video buffer can be queued to a device
endpoint for filling (input ep) or consuming (output ep) operation, once
the operation is achieved, buffer can be dequeued for post-processing,
release or reuse.

Controls
========

A video control is accessed and identified by a CID (control identifier). It
represents a video control property. Different devices will have different
controls available which can be generic, related to a device class or vendor
specific. The set/get control functions provide a generic scalable interface
to handle and create controls.

Link Frequency and Pixel Rate
=============================

The link frequency is the frequency of the data bus between a transmitter, such as an image
sensor, and its receiver: the pixel clock of a parallel bus, the lane clock of a MIPI CSI-2 bus.
The pixel rate is the number of pixels that the transmitter produces per second. Each part of a
video pipeline has one role:

* The board devicetree lists the link frequencies allowed on the board in the
  ``link-frequencies`` property of the transmitter endpoint. This is where the limits of the
  transmitter, of the receiver and of the board meet. An endpoint without this property does not
  restrict the transmitter driver.
* The transmitter driver only uses the listed frequencies. It reports the one in use with the
  :c:macro:`VIDEO_CID_LINK_FREQ` control and its pixel rate with the
  :c:macro:`VIDEO_CID_PIXEL_RATE` control. Its initialization fails when it supports none of the
  listed frequencies. When several listed frequencies are possible, the transmitter driver
  chooses one, and may make the control writable to let the application choose among them.
* The receiver driver reads these controls from its source device, for instance with
  :c:func:`video_get_csi_link_freq`, to configure itself or to refuse a frequency that it cannot
  handle when the stream starts. It does not provide these controls and does not set them.
* The application has nothing to do for a stream to start.

Example of an image sensor that may only use a 456 MHz link frequency on its board:

.. code-block:: devicetree

   &i2c0 {
       sensor@10 {
           port {
               sensor_ep_out: endpoint {
                   remote-endpoint-label = "receiver_ep_in";
                   link-frequencies = <456000000>;
               };
           };
       };
   };

Configuration Options
*********************

Related configuration options:

* :kconfig:option:`CONFIG_VIDEO`

API Reference
*************

.. doxygengroup:: video_api

.. doxygengroup:: video_interface

.. doxygengroup:: video_control_ids
