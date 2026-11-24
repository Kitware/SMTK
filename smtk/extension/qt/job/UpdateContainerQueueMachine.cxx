//=========================================================================
//  Copyright (c) Kitware, Inc.
//  All rights reserved.
//  See LICENSE.txt for details.
//
//  This software is distributed WITHOUT ANY WARRANTY; without even
//  the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
//  PURPOSE.  See the above copyright notice for more information.
//=========================================================================

#include "smtk/extension/qt/job/UpdateContainerQueueMachine.h"
#include "smtk/extension/qt/job/UpdateContainerQueueMachine_xml.h"

#include "smtk/extension/qt/job/ContainerQueue.h"

#include "smtk/job/Job.h"
#include "smtk/job/Queue.h"

#include "smtk/attribute/Attribute.h"
#include "smtk/attribute/ComponentItem.h"
#include "smtk/attribute/IntItem.h"
#include "smtk/attribute/Resource.h"
#include "smtk/attribute/ResourceItem.h"
#include "smtk/attribute/StringItem.h"
#include "smtk/attribute/VoidItem.h"

#include "smtk/io/Logger.h"

#include "smtk/common/CompilerInformation.h"

#include <QProcess>
#include <QString>

// Note that SMTK_PLATFORM_UNIX should only be set on non-macos platforms
// as podman on macos requires a virtual machine.
#if !defined(_WIN32) && !defined(__CYGWIN__)
#ifdef __APPLE__
#define SMTK_PLATFORM_UNIX 0
#else
#define SMTK_PLATFORM_UNIX 1
#endif
#else
#define SMTK_PLATFORM_UNIX 0
#endif

#if SMTK_PLATFORM_UNIX
#include <unistd.h> // For sysconf()
#endif

namespace smtk
{
namespace qt
{
namespace job
{

UpdateContainerQueueMachine::Result UpdateContainerQueueMachine::operateInternal()
{
  auto params = this->parameters();
  auto queue = params->associations()->valueAs<smtk::qt::job::ContainerQueue>();
  if (!queue)
  {
    return this->createResult(smtk::operation::Operation::Outcome::FAILED);
  }

#if SMTK_PLATFORM_UNIX
  // On linux, only use a virtual machine if forced to by an environment variable.
  auto* forceVM = std::getenv("SMTK_PODMAN_MACHINE");
  if (!forceVM || !forceVM[0])
  {
    // By default (no environment variable set or it is empty),
    // we do not need (or want) to create a podman machine.
    auto result = this->createResult(smtk::operation::Operation::Outcome::SUCCEEDED);

    // Set the maximum job size (if the queue was initialized by its Registrar
    // with -1 as the maximum job size) based on the number of available CPUs.
    int maxJobSize = 0;
#ifdef _SC_NPROCESSORS_ONLN
    maxJobSize = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
#endif
    if (maxJobSize > 0)
    {
      // Containers should use at most half the processors
      maxJobSize = (maxJobSize > 1 ? maxJobSize / 2 : 1);
      // This call will only update the maximum size if
      // the registrar initialized the m_maximumSize ivar to -1.
      // This allows queues to have limits unrelated to the actual
      // core count of a machine.
      queue->setMaximumJobSize(maxJobSize);
    }

    // Mark the queue as online.
    // TODO: If the queue was offline, should we add it to the result?
    queue->setQueueOnline(true);

    return result;
  }
#endif

  bool ok = true;
  bool machineExists = false;
  bool needToRemove = false;
  bool isRunning = false;
  {
    // 0. List machines and see whether machine exists for this queue (and if it is running).
    QProcess proc;
    QStringList processArguments;
    proc.setProgram(QString::fromStdString(queue->engineExecutable().string()));
    processArguments << "machine"
                     << "inspect" << QString::fromStdString(queue->name());
    proc.setArguments(processArguments);
    proc.start();
    if (!proc.waitForFinished(-1) || proc.exitStatus() != QProcess::NormalExit)
    {
      smtkErrorMacro(
        this->log(),
        "Could not inspect the container machine using " << proc.program().toStdString() << ": "
                                                         << proc.errorString().toStdString());
      queue->setQueueOnline(false);
      return this->createResult(smtk::operation::Operation::Outcome::FAILED);
    }
    // An unsuccessful inspect is expected when the named machine does not exist.
    if (proc.exitCode() == 0)
    {
      auto machineInfo = nlohmann::json::parse(proc.readAllStandardOutput().toStdString());
      // std::cout << "inspected: " << machineInfo.dump(2) << "\n";
      // Check whether we need to recreate or start.
      if (machineInfo.empty())
      {
        machineExists = false;
        isRunning = false;
      }
      else
      {
        machineExists = true;
        isRunning = (machineInfo[0]["State"] == "Running");
        queue->setMaximumJobSize(machineInfo[0]["Resources"]["CPUs"].get<int>());
      }
    }
  }

  // If the root job directory doesn't match the existing machine, we need to remove
  // and re-create the machine.
  needToRemove = !queue->checkQueueRoot(queue->rootJobDirectory());

  // 1. Run "podman machine stop {queue->name()}" allowing failure
  // 2. Run "podman machine rm -f {queue->name()}" allowing failure
  // 3. Run "podman machine init -v {queue->rootJobDirectory()}:{queue->rootJobDirectory()} {queue->name()}" prohibiting failure
  // 4. Run "podman machine start {queue->name()}" prohibiting failure
  if (machineExists && needToRemove && isRunning)
  { // 1. Stop machine
    QProcess proc;
    QStringList processArguments;
    proc.setProgram(QString::fromStdString(queue->engineExecutable().string()));
    processArguments << "machine"
                     << "stop" << QString::fromStdString(queue->name());
    proc.setArguments(processArguments);
    proc.start();
    proc.waitForFinished(-1);
    // Ignore exit status and code.
    auto startLog = proc.readAllStandardOutput().toStdString();
    auto startErr = proc.readAllStandardError().toStdString();
    smtkWarningMacro(
      this->log(),
      "Stop machine\n\n"
        << startLog << "\nok=" << (ok ? "Y" : "N") << "\n\n"
        << startErr << "\n");
  }
  if (machineExists && needToRemove)
  { // 2. Remove machine
    machineExists = false;
    QProcess proc;
    QStringList processArguments;
    proc.setProgram(QString::fromStdString(queue->engineExecutable().string()));
    processArguments << "machine"
                     << "rm"
                     << "-f" << QString::fromStdString(queue->name());
    proc.setArguments(processArguments);
    proc.start();
    proc.waitForFinished(-1);
    // Ignore exit status and code.
    auto startLog = proc.readAllStandardOutput().toStdString();
    auto startErr = proc.readAllStandardError().toStdString();
    smtkWarningMacro(
      this->log(),
      "Remove machine\n"
        << startLog << "\nok=" << (ok ? "Y" : "N") << "\n\n"
        << startErr << "\n");
  }
  if (!machineExists)
  { // 3. Create machine
    isRunning = false;
    QProcess proc;
    QStringList processArguments;
    proc.setProgram(QString::fromStdString(queue->engineExecutable().string()));
    QString mp = queue->rootJobDirectoryAsString();
    QString mountSpec = mp + ":" + mp;
    std::cerr << "Creating maching with mount -v " << mountSpec.toStdString() << "\n";
    processArguments << "machine"
                     << "init"
                     << "-v" << mountSpec << QString::fromStdString(queue->name());
    proc.setArguments(processArguments);
    proc.start();
    // If this fails, the job has failed and the queue is in a bad state.
    ok =
      proc.waitForFinished(-1) && proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
    // std::cerr << proc.readAllStdout().toStdString() << "\n";
    if (ok)
    {
      queue->setMetadata("root_job_directory", queue->rootJobDirectory().string());
    }
    auto startLog = proc.readAllStandardOutput().toStdString();
    auto startErr = proc.readAllStandardError().toStdString();
    smtkWarningMacro(
      this->log(),
      "Create machine\n"
        << startLog << "\nok=" << (ok ? "Y" : "N") << "\n"
        << startErr << "\n");
  }
  if (ok && !isRunning)
  { // 4. Start machine
    QProcess proc;
    QStringList processArguments;
    proc.setProgram(QString::fromStdString(queue->engineExecutable().string()));
    processArguments << "machine"
                     << "start" << QString::fromStdString(queue->name());
    proc.setArguments(processArguments);
    proc.start();
    // If this fails, the job has failed and the queue is in a bad state.
    ok =
      proc.waitForFinished(-1) && proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
    auto startLog = proc.readAllStandardOutput().toStdString();
    auto startErr = proc.readAllStandardError().toStdString();
    if (!ok && startErr.find("already running") != std::string::npos)
    {
      ok = true;
    }
    smtkWarningMacro(
      this->log(),
      "Machine start\n"
        << startLog << "\nok=" << (ok ? "Y" : "N") << "\n\n"
        << startErr << "\n");
#if 0
    { // Debug printout of machine state
      QStringList processArguments2;
      processArguments2 << "machine" << "inspect" << QString::fromStdString(queue->name());
      proc.setArguments(processArguments2);
      proc.start();
      proc.waitForFinished(-1);
      startLog = proc.readAllStandardOutput().toStdString();
      std::cerr << "\n\n" << startLog << "\n\n\n";
    }
#endif // 0
  }

  // Set the queue as online (true) or offline (false):
  // TODO: If the queue was modified, should we add it to the result?
  queue->setQueueOnline(ok);

  auto result = this->createResult(
    ok ? smtk::operation::Operation::Outcome::SUCCEEDED
       : smtk::operation::Operation::Outcome::FAILED);
  return result;
}

const char* UpdateContainerQueueMachine::xmlDescription() const
{
  return UpdateContainerQueueMachine_xml;
}
} // namespace job
} // namespace qt
} // namespace smtk
