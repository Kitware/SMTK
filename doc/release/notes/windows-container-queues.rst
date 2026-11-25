ParaView Extensions
===================

Enable container job queues on Windows
--------------------------------------

Windows builds of SMTK-based applications such as CorpsFoam now offer a local
container queue when Podman is on the application's ``PATH`` or a supported
executable is configured through **Container Engine Path**. If the engine is
unavailable at startup, the application skips creating the container queue and
keeps its existing job queues available. Applying a valid engine path in
Preferences enables the container queue in the current session.

On all platforms, ``ContainerQueue::createOrRestore()`` returns a null pointer
when it cannot find the selected executable. Callers should check the result
before using the queue.
