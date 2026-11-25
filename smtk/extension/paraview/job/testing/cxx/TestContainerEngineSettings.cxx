//=========================================================================
//  Copyright (c) Kitware, Inc.
//  All rights reserved.
//  See LICENSE.txt for details.
//
//  This software is distributed WITHOUT ANY WARRANTY; without even
//  the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
//  PURPOSE.  See the above copyright notice for more information.
//=========================================================================
/**\brief Verify that container queues honor the applied container engine setting.
 *
 * The regression allowed Preferences to display a saved absolute Podman path
 * while the C++ settings object and job queue retained the default "podman"
 * command. On macOS, jobs could then work when launched from Terminal but fail
 * when launched from Finder, whose PATH did not include Podman's directory.
 *
 * This test loads the real SMTK settings plugin and exercises the job registrar
 * with a built-in ParaView session. It checks that:
 * - A missing engine leaves the shell queue active and creates no container queue.
 * - A saved executable path enables a queue when Podman is absent from PATH.
 * - Applying an executable path can enable a queue after startup.
 * - A queue created before settings load receives the saved absolute path.
 * - The settings proxy forwards the path to the C++ settings object.
 * - Pending edits leave queues unchanged; applied edits update the path and
 *   engine type in existing queues.
 * - Queues created after settings load receive the configured path as well.
 * - Clearing the setting restores "podman" in every queue without writing that
 *   fallback back into the user's empty setting.
 * - Machine setup fails cleanly if the configured executable disappears.
 *
 * Paths containing spaces are intentional. The test uses copies of its own
 * executable for discovery and avoids launching those copies.
 * Queue storage and Qt preferences use temporary directories. CTest passes the
 * settings plugin path as argv[1] and --disable-registry to avoid loading or
 * saving the user's ParaView settings.
 */
#include "smtk/attribute/IntItem.h"
#include "smtk/common/Managers.h"
#include "smtk/common/Paths.h"
#include "smtk/common/testing/cxx/helpers.h"
#include "smtk/extension/paraview/job/Registrar.h"
#include "smtk/extension/paraview/server/vtkSMTKSettings.h"
#include "smtk/extension/qt/job/ContainerQueue.h"
#include "smtk/extension/qt/job/ShellQueue.h"
#include "smtk/extension/qt/job/UpdateContainerQueueMachine.h"
#include "smtk/job/Manager.h"
#include "smtk/operation/Manager.h"
#include "smtk/resource/Manager.h"

#include "pqApplicationCore.h"
#include "pqObjectBuilder.h"
#include "pqServer.h"
#include "pqServerResource.h"
#include "vtkSMPluginManager.h"
#include "vtkSMPropertyHelper.h"
#include "vtkSMProxy.h"
#include "vtkSMProxyManager.h"
#include "vtkSMSessionProxyManager.h"
#include "vtkSMSettings.h"
#include "vtkSMUncheckedPropertyHelper.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QVariant>

namespace
{
// Isolate the real registrar's SQLite queue persistence on every platform,
// including macOS, where changing HOME does not change Application Support.
class TestPaths : public smtk::common::Paths
{
public:
  static void useConfigurationDirectory(const std::string& directory)
  {
    TestPaths paths;
    paths.userConfigurationDirectory();
    s_userConfigurationDirectory = directory;
  }
};

smtk::common::Managers::Ptr createManagers()
{
  auto managers = smtk::common::Managers::create();
  managers->insert(smtk::resource::Manager::create());
  managers->insert(smtk::operation::Manager::create());
  managers->insert(smtk::job::Manager::create());
  return managers;
}

void testMissingEngineDuringMachineSetup(
  smtk::qt::job::ContainerQueue& queue,
  const QString& executable)
{
  test(QFile::remove(executable), "Simulate removal of a previously available executable.");
  queue.setProperty("engineExecutable", executable);
  // Exercise the machine setup path on Linux as well as Windows and macOS.
  qputenv("SMTK_PODMAN_MACHINE", "1");
  auto setup = smtk::qt::job::UpdateContainerQueueMachine::create();
  test(setup->parameters()->associate(queue.shared_from_this()), "Select the queue to initialize.");
  test(
    setup->operate()->findInt("outcome")->value() ==
        static_cast<int>(smtk::operation::Operation::Outcome::FAILED) &&
      !queue.queueOnline(),
    "A missing executable must fail machine setup and leave the queue offline.");
}
} // namespace

int main(int argc, char** argv)
{
  QApplication app(argc, argv);
  QTemporaryDir directory;
  test(directory.isValid(), "Create isolated queue storage.");
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());
  pqApplicationCore core(argc, argv);
  test(
    vtkSMProxyManager::GetProxyManager()->GetPluginManager()->LoadLocalPlugin(argv[1]),
    "Load the real SMTK settings proxy and its client-server bindings.");
  TestPaths::useConfigurationDirectory(directory.path().toStdString());

  QDir testDirectory(directory.path());
  test(testDirectory.mkpath("path") && testDirectory.mkpath("test tools"), "Create search paths.");
#ifdef Q_OS_WIN
  const QString extension = ".exe";
#else
  const QString extension;
#endif
  const auto defaultEngine = testDirectory.filePath("path/podman" + extension);
  const auto savedEngine = testDirectory.filePath("test tools/Podman" + extension);
  const auto appliedEngine = testDirectory.filePath("test tools/docker" + extension);
  const auto testExecutable = QCoreApplication::applicationFilePath();
  test(
    QFile::copy(testExecutable, savedEngine) && QFile::copy(testExecutable, appliedEngine),
    "Create executable fixtures outside PATH.");
  qputenv("PATH", testDirectory.filePath("path").toLocal8Bit());
  test(
    QStandardPaths::findExecutable("podman").isEmpty(), "Isolate the test from installed Podman.");

  using Registrar = smtk::extension::paraview::job::Registrar;
  auto fallbackManagers = createManagers();
  auto fallbackJobs = fallbackManagers->get<smtk::job::Manager::Ptr>();
  auto shell = smtk::qt::job::ShellQueue::createOrRestore<smtk::qt::job::ShellQueue>(
    "test_shell_queue", "Shell fallback", "localhost");
  test(fallbackJobs->queues().manage(shell), "Register the shell queue.");
  fallbackJobs->activeQueue().switchTo(shell.get());
  auto* localSettings = vtkSMTKSettings::GetInstance();
  localSettings->SetProjectsRootFolder(directory.path().toStdString().c_str());
  Registrar::registerTo(fallbackManagers);
  test(
    !fallbackJobs->queues().findByName("container_queue") &&
      fallbackJobs->defaultQueue() == shell.get(),
    "Missing Podman must leave the shell queue active.");
  localSettings->SetProjectsRootFolder("");

  test(QFile::copy(testExecutable, defaultEngine), "Put a discoverable Podman on PATH.");
  auto managers = createManagers();
  auto jobs = managers->get<smtk::job::Manager::Ptr>();
  // Create the queue before the session loads its saved settings. An empty
  // project root avoids starting or reconfiguring any Podman machine.
  Registrar::registerTo(managers);
  auto* queue = dynamic_cast<smtk::qt::job::ContainerQueue*>(jobs->defaultQueue());
  test(queue != nullptr, "The registrar must create an active container queue.");
  test(queue->engineExecutable() == "podman", "The initial queue uses the default engine.");
  test(QFile::remove(defaultEngine), "Remove Podman from PATH again.");

  vtkSMSettings::GetInstance()->ClearAllSettings();
  const auto savedPath = savedEngine.toStdString();
  const auto appliedPath = appliedEngine.toStdString();
  vtkSMSettings::GetInstance()->SetSetting(".settings.SMTKSettings.ContainerEnginePath", savedPath);
  auto* server = core.getObjectBuilder()->createServer(pqServerResource("builtin:"));
  test(server != nullptr, "Create a session that loads saved settings.");
  auto* settings = server->proxyManager()->GetProxy("settings", "SMTKSettings");
  test(settings != nullptr, "The session must register SMTK settings.");
  // Let the registrar apply the settings after ParaView finishes loading them.
  QCoreApplication::processEvents();
  test(
    queue->engineExecutable() == savedPath,
    "A queue created before settings load must receive the saved absolute path.");
  test(
    std::string(localSettings->GetContainerEnginePath()) == savedPath,
    "The settings proxy must call the C++ container engine setter.");
  auto* recoveredQueue = dynamic_cast<smtk::qt::job::ContainerQueue*>(fallbackJobs->defaultQueue());
  test(
    recoveredQueue && recoveredQueue->engineExecutable() == savedPath,
    "Loading a valid saved path must enable the container queue with Podman absent from PATH.");

  vtkSMUncheckedPropertyHelper(settings, "ContainerEnginePath").Set(appliedPath.c_str());
  QCoreApplication::processEvents();
  test(
    queue->engineExecutable() == savedPath,
    "Unapplied settings edits must not change the engine used by existing jobs.");
  vtkSMPropertyHelper(settings, "ContainerEnginePath").Set(appliedPath.c_str());
  const auto projectsRoot = directory.path().toStdString();
  vtkSMPropertyHelper(settings, "ProjectsRootFolder").Set(projectsRoot.c_str());
  settings->UpdateVTKObjects();
  QCoreApplication::processEvents();
  test(
    queue->engineExecutable() == appliedPath && queue->engine().data() == "docker",
    "Changing the applied setting must update the existing queue's path and engine.");
  test(
    std::string(localSettings->GetContainerEnginePath()) == appliedPath,
    "Applied changes must also reach the C++ settings object.");
  test(
    queue->property("rootJobDirectory").toString() == directory.path(),
    "Apply the projects root with the new engine.");

  auto lateManagers = createManagers();
  auto lateJobs = lateManagers->get<smtk::job::Manager::Ptr>();
  Registrar::registerTo(lateManagers);
  auto* lateQueue = dynamic_cast<smtk::qt::job::ContainerQueue*>(lateJobs->defaultQueue());
  test(
    lateQueue && lateQueue->engineExecutable() == appliedPath,
    "Queues registered after settings load must also receive the configured engine.");

  // Clear the root while Docker is selected to avoid triggering Podman machine setup.
  vtkSMPropertyHelper(settings, "ProjectsRootFolder").Set("");
  settings->UpdateVTKObjects();
  QCoreApplication::processEvents();
  vtkSMPropertyHelper(settings, "ContainerEnginePath").Set("");
  settings->UpdateVTKObjects();
  QCoreApplication::processEvents();
  test(
    queue->engineExecutable() == "podman" && lateQueue->engineExecutable() == "podman",
    "Clearing the path must restore the default engine in all registered queues.");
  test(
    std::string(vtkSMPropertyHelper(settings, "ContainerEnginePath").GetAsString()).empty(),
    "The queue's default must not overwrite the user's empty setting.");

  // Keep the session open and start again with only the shell queue available.
  Registrar::unregisterFrom(fallbackManagers);
  fallbackJobs->activeQueue().switchTo(shell.get());
  Registrar::registerTo(fallbackManagers);
  vtkSMUncheckedPropertyHelper(settings, "ContainerEnginePath").Set(appliedPath.c_str());
  QCoreApplication::processEvents();
  test(
    fallbackJobs->defaultQueue() == shell.get() &&
      !fallbackJobs->queues().findByName("container_queue"),
    "A pending path must leave the shell queue active.");
  vtkSMPropertyHelper(settings, "ContainerEnginePath").Set(appliedPath.c_str());
  settings->UpdateVTKObjects();
  QCoreApplication::processEvents();
  test(
    dynamic_cast<smtk::qt::job::ContainerQueue*>(fallbackJobs->defaultQueue()) != nullptr,
    "Applying an available engine must create the queue without reconnecting.");

  testMissingEngineDuringMachineSetup(*queue, savedEngine);

  Registrar::unregisterFrom(lateManagers);
  Registrar::unregisterFrom(fallbackManagers);
  Registrar::unregisterFrom(managers);
  core.getObjectBuilder()->removeServer(server);
  return 0;
}
